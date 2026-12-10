"""Run with `neurus script run --file samples/neural/render_graph_mlp.py`."""

import neurus

graph = neurus.render.graph.create()
neural = graph.add("NeuralPass", id="neural_mlp")
graph.connect(graph.nodes["compose"].outputs["outputComposed"], neural.inputs["image"])
graph.connect(neural.outputs["outputImage"], graph.outputs["color"])

shader = neural.shader
shader.code = '''from neurus.render.neural import Pass
import torch

class NeuralPass(Pass):
    def __init__(self):
        super().__init__()
        torch.manual_seed(7)
        self.def_input("image", shape=("H", "W", 4), dtype=torch.float16)
        self.def_output("outputImage", like="image")
        self.nn = torch.nn.Sequential(
            torch.nn.Linear(4, 8), torch.nn.ReLU(), torch.nn.Linear(8, 4)
        ).half()

    def forward(self, image):
        transformed = image[..., :3] * 0.5 + self.nn(image)[..., :3] * 0.2
        return torch.cat((transformed, image[..., 3:]), dim=-1).contiguous()
'''
shader.compile()
print("neural_mlp ready", shader.uid)
