"""Author-facing PyTorch module with named input/output metadata."""

import keyword
from types import MappingProxyType

import torch
from torch import nn

from .specs import TensorSpec


class Pass(nn.Module):
    """Implement forward normally. The host executor handles the bridge boundary."""

    def __init__(self):
        super().__init__()
        self._input_specs = {}
        self._output_specs = {}
        self._camera_inputs = set()

    @property
    def input_specs(self):
        return MappingProxyType(self._input_specs)

    @property
    def output_specs(self):
        return MappingProxyType(self._output_specs)

    @property
    def camera_inputs(self):
        return frozenset(self._camera_inputs)

    def def_camera(self, name="camera"):
        if name != "camera":
            raise ValueError(f"Unsupported camera input port: {name!r}")
        if name in self._camera_inputs:
            raise ValueError(f"Duplicate port: {name}")
        if name in self._input_specs or name in self._output_specs:
            raise ValueError(f"Camera input conflicts with port: {name}")
        self._camera_inputs.add(name)

    def def_input(self, name, *, shape, dtype=torch.float32):
        self._declare(self._input_specs, name, TensorSpec(shape, dtype))

    def def_output(self, name, *, shape=None, dtype=None, like=None):
        if like is not None:
            if shape is not None or dtype is not None:
                raise ValueError("like cannot be combined with shape or dtype")
            if like not in self._input_specs:
                raise ValueError(f"Unknown input for like: {like!r}")
            spec = self._input_specs[like]
        else:
            if shape is None:
                raise ValueError("Output requires shape or like")
            spec = TensorSpec(shape, torch.float32 if dtype is None else dtype)
        self._declare(self._output_specs, name, spec)

    def _declare(self, ports, name, spec):
        if not isinstance(name, str) or not name.isidentifier() or keyword.iskeyword(name):
            raise ValueError(f"Invalid port name: {name!r}")
        if name in self._camera_inputs:
            raise ValueError(f"Port conflicts with camera input: {name}")
        if name in ports:
            raise ValueError(f"Duplicate port: {name}")
        ports[name] = spec
