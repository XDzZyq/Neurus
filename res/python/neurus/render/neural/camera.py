"""Camera matrices exposed to neural passes as row-major torch buffers."""

import torch
from torch import nn


class Camera(nn.Module):
    """View-projection and view matrices as 4x4 float32 buffers.

    Matrices use standard mathematical row-major storage matching CameraUBO:
    ``camera.view_proj @ v`` equals the GLSL ``viewProj * v`` result and
    ``camera.view @ v`` equals ``view * v``. Buffers follow ``.to(device)``;
    Camera owns no trainable parameters.
    """

    def __init__(self, view_proj, view):
        super().__init__()
        view_proj = self._validate_matrix(view_proj, "view_proj")
        view = self._validate_matrix(view, "view")
        if view_proj.device != view.device:
            raise ValueError(
                f"camera matrices must share one device, received "
                f"{view_proj.device} and {view.device}"
            )
        self.register_buffer("view_proj", view_proj)
        self.register_buffer("view", view)

    @staticmethod
    def _validate_matrix(matrix, name):
        if not isinstance(matrix, torch.Tensor):
            raise TypeError(
                f"camera {name}: expected torch.Tensor, received {type(matrix).__name__}"
            )
        if tuple(matrix.shape) != (4, 4):
            raise ValueError(
                f"camera {name}: expected shape (4, 4), received {tuple(matrix.shape)}"
            )
        if matrix.dtype != torch.float32:
            raise ValueError(
                f"camera {name}: expected dtype float32, received {matrix.dtype}"
            )
        return matrix
