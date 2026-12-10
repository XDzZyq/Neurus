"""Host tests use the same public graph API available to plugin entry points."""

import unittest

import neurus


class TemplateTests(unittest.TestCase):
    def test_preview_graph_and_independent_pass(self):
        graph = neurus.render.graph.apply_template("studio:preview")
        self.assertEqual(len(graph.nodes), 8)
        self.assertIn("tint", graph.nodes)
        self.assertEqual(graph.outputs["color"].source.node, "fxaa")

        imported = graph.add_template("studio:tint")
        self.assertEqual(imported.kind, "CustomComputePass")
        self.assertNotEqual(imported.shader.uid, graph.nodes["tint"].shader.uid)
        self.assertEqual(len(graph.nodes), 9)
