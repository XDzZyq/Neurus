"""Insert camera-driven screen-space reflections into the default scene graph."""

import neurus


def install_ssr():
    """Add an editable custom pass between Lighting and Compose, in one undo step."""
    graph = neurus.render.graph
    required = {"geometry", "lighting", "compose", "camera"}
    missing = required - set(graph.nodes)
    if missing:
        raise ValueError(f"SSR example requires the default graph nodes: {sorted(missing)}")
    if "ssr" in graph.nodes:
        raise ValueError("The graph already has an 'ssr' node; edit it or undo its installation first")

    graph.create()
    effect = graph.add("CustomComputePass", id="ssr")
    shader = neurus.shader.load_shader("res/shaders/compute/ssr.comp.glsl", name="Screen Space Reflections")
    shader.compute.compile()
    effect.shader = shader
    for source_node, source_port, input_port in (
        ("lighting", "outputImage", "sceneColor"),
        ("geometry", "gPosition", "worldPosition"),
        ("geometry", "gNormal", "viewNormal"),
        ("geometry", "gMetallicRoughness", "metallicRoughness"),
        ("geometry", "gAlbedo", "albedo"),
        ("camera", "camera", "camera"),
    ):
        graph.connect(graph.nodes[source_node].outputs[source_port], effect.inputs[input_port])
    graph.connect(effect.outputs["outputImage"], graph.nodes["compose"].inputs["gHDRColor"])
    diagnostics = graph.publish()
    if diagnostics:
        raise RuntimeError("SSR publication failed: " + "; ".join(d.message for d in diagnostics))
    return effect


if __name__ == "__main__":
    install_ssr()
