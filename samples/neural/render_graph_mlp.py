"""Run with `neurus script run --file samples/neural/render_graph_mlp.py`.

Exercises a dynamic neural pass with two named image inputs, a named camera
input, a LightingData StorageBuffer input and two named image outputs.
"""

import neurus

graph = neurus.render.graph.create()
neural = graph.add("NeuralPass", id="neural_mlp")
shader = neural.shader
shader.code = '''from neurus.render.neural import Pass
import torch

class NeuralPass(Pass):
    def __init__(self):
        super().__init__()
        torch.manual_seed(7)
        self.def_input("base", shape=("H", "W", 4), dtype=torch.float32, format="rgba16f")
        self.def_input("aux", shape=("H", "W", 4), dtype=torch.float32, format="rgba16f")
        self.def_camera("camera")
        self.def_buffer_input("points", type="StorageBuffer", shape=("N", 12), dtype=torch.float32)
        self.def_output("outputImage", like="base")
        self.def_output("residual", like="base")
        self.nn = torch.nn.Sequential(
            torch.nn.Linear(4, 8), torch.nn.ReLU(), torch.nn.Linear(8, 4)
        )

    def forward(self, base, aux, camera, points):
        mixed = (
            base * 0.5
            + aux * 0.2
            + points[:, 3].mean() * 0.01
            + camera.view_proj[0, 1] * 0.05
        )
        outputImage = torch.cat((mixed[..., :3], base[..., 3:]), dim=-1)
        return {"outputImage": outputImage.contiguous(), "residual": self.nn(mixed).contiguous()}
'''
shader.compile()

g = graph
g.connect(g.nodes["fxaa"].outputs["outputFXAA"], neural.inputs["base"])
g.connect(g.nodes["geometry"].outputs["gPosition"], neural.inputs["aux"])
g.connect(g.nodes["camera"].outputs["camera"], neural.inputs["camera"])
g.connect(g.nodes["lighting_data"].outputs["pointLights"], neural.inputs["points"])
g.connect(neural.outputs["outputImage"], g.outputs["color"])

diagnostics = g.publish()
assert not diagnostics, [f"{d.node}.{d.port}: {d.message}" for d in diagnostics]
print("neural_mlp ready", shader.uid)
