"""Run inside Neurus's Script Console with Bridge and CPU PyTorch installed."""

import torch
from torch import nn

from neurus_bridge import NeurusBridge
from neurus.render.neural import Pass, PassExecutor


class NeuralPass(Pass):
    def __init__(self):
        super().__init__()
        self.def_input("pos", shape=("H", "W", 3))
        self.def_output("deep_pos", like="pos")
        self.nn = nn.Sequential(nn.Linear(3, 16), nn.ReLU(), nn.Linear(16, 3))

    def forward(self, pos):
        return self.nn(pos)


def main():
    torch.manual_seed(7)
    bridge = NeurusBridge()
    positions = bridge.allocate((8, 8, 3))
    view = torch.from_dlpack(positions)
    view.copy_(torch.linspace(-1, 1, view.numel()).reshape(view.shape))

    model = NeuralPass().eval()
    result = PassExecutor(model, bridge).execute(pos=positions)
    actual = torch.from_dlpack(result["deep_pos"])
    with torch.inference_mode():
        torch.testing.assert_close(actual, model(view))
    print(f"CPU DLPack pass: {tuple(actual.shape)}, {actual.dtype}, parity verified")


if __name__ == "__main__":
    main()
