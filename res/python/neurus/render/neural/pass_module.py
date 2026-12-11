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

    @property
    def input_specs(self):
        return MappingProxyType(self._input_specs)

    @property
    def output_specs(self):
        return MappingProxyType(self._output_specs)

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

    @staticmethod
    def _declare(ports, name, spec):
        if not isinstance(name, str) or not name.isidentifier() or keyword.iskeyword(name):
            raise ValueError(f"Invalid port name: {name!r}")
        if name in ports:
            raise ValueError(f"Duplicate port: {name}")
        ports[name] = spec
