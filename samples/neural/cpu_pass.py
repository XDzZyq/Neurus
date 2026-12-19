"""Run inside Neurus's Script Console with Bridge and CPU PyTorch installed."""

import torch
from torch import nn

from neurus_bridge import NeurusBridge
from neurus.render.neural import Camera, Pass, PassExecutor


class NeuralPass(Pass):
    def __init__(self):
        super().__init__()
        self.def_input("pos", shape=("H", "W", 4), dtype=torch.float32, format="rgba16f")
        self.def_camera("camera")
        self.def_buffer_input(
            "lights", type="StorageBuffer", shape=("N", 12), dtype=torch.float32
        )
        self.def_output("deep_pos", like="pos")
        self.def_output("aux", like="pos")
        self.nn = nn.Sequential(nn.Linear(4, 16), nn.ReLU(), nn.Linear(16, 4))

    def forward(self, pos, camera, lights):
        factor = 1.0 + 0.5 * camera.view_proj[0, 1] + 0.01 * lights[:, 3].mean()
        transformed = self.nn(pos) * factor
        return {"deep_pos": transformed, "aux": pos + transformed}


def main():
    torch.manual_seed(7)
    bridge = NeurusBridge()
    positions = bridge.allocate((8, 8, 4), "float32")
    view = torch.from_dlpack(positions)
    view.copy_(torch.linspace(-1, 1, view.numel()).reshape(view.shape))

    lights = torch.ones((2, 12), dtype=torch.float32)
    lights[:, 3] = torch.tensor([10.0, 20.0])
    view_proj = torch.eye(4, dtype=torch.float32)
    view_proj[0, 1] = 0.25
    camera = Camera(view_proj, torch.eye(4, dtype=torch.float32))

    model = NeuralPass().eval()
    result = PassExecutor(model, bridge).execute(
        pos=positions, camera=camera, lights=lights
    )
    with torch.inference_mode():
        expected = model(view, camera, lights)
    for name, value in expected.items():
        actual = torch.from_dlpack(result[name])
        torch.testing.assert_close(actual, value)
    deep_pos = torch.from_dlpack(result["deep_pos"])
    print(
        f"CPU DLPack pass: {tuple(deep_pos.shape)}, {deep_pos.dtype}, "
        f"camera + SSBO, {len(result)} outputs, parity verified"
    )


if __name__ == "__main__":
    main()
