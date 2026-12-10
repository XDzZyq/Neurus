"""Python entry points invoked only when selected by the host."""


def prepare_scene(ctx):
    import neurus

    node = neurus.render.graph.add_template("studio:tint")
    return {"node": node.name, "namespace": ctx["namespace"]}


def analyze(ctx, argv):
    import neurus

    if argv == ["--exercise-templates"]:
        graph = neurus.render.graph.apply_template("studio:preview")
        node = graph.add_template("studio:tint")
        return {"namespace": ctx["namespace"], "added_node": node.name,
                "graph_nodes": len(graph.nodes)}
    return {"namespace": ctx["namespace"], "argv": argv}
