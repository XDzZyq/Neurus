"""Author-facing PyTorch module with named input/output metadata."""

import keyword
from types import MappingProxyType

from torch import nn

from .specs import BufferSpec, DTYPE_NAMES, TensorSpec

_RESERVED_PORT_NAMES = frozenset({"outputs", "output_storage_dtypes"})


class Pass(nn.Module):
    """Implement forward normally. The host executor handles the bridge boundary."""

    def __init__(self):
        super().__init__()
        self._input_specs = {}
        self._output_specs = {}
        self._camera_inputs = set()
        self._buffer_inputs = {}
        self._input_order = []

    @property
    def input_specs(self):
        return MappingProxyType(self._input_specs)

    @property
    def output_specs(self):
        return MappingProxyType(self._output_specs)

    @property
    def camera_inputs(self):
        return frozenset(self._camera_inputs)

    @property
    def buffer_inputs(self):
        return MappingProxyType(self._buffer_inputs)

    def def_camera(self, name="camera"):
        self._declare_input_name(name)
        self._camera_inputs.add(name)
        self._input_order.append(name)

    def def_input(self, name, *, shape, dtype=None, format=None, usage=None):
        self._declare_input_name(name)
        self._input_specs[name] = TensorSpec(shape, dtype, format, usage)
        self._input_order.append(name)

    def def_output(self, name, *, shape=None, dtype=None, like=None, format=None, usage=None):
        self._validate_port_name(name)
        if name in self._output_specs:
            raise ValueError(f"Duplicate output port: {name}")
        if like is not None:
            if shape is not None or dtype is not None or format is not None or usage is not None:
                raise ValueError("like cannot be combined with shape, dtype, format, or usage")
            if like not in self._input_specs:
                raise ValueError(f"Unknown input for like: {like!r}")
            spec = self._input_specs[like]
        else:
            if shape is None:
                raise ValueError("Output requires shape or like")
            spec = TensorSpec(shape, dtype, format, usage)
        self._output_specs[name] = spec

    def def_buffer_input(self, name, *, type="StorageBuffer", shape, dtype):
        self._declare_input_name(name)
        self._buffer_inputs[name] = BufferSpec(type, shape, dtype)
        self._input_order.append(name)

    def describe_ports(self):
        inputs = []
        for name in self._input_order:
            if name in self._input_specs:
                spec = self._input_specs[name]
                inputs.append({
                    "kind": "image",
                    "name": name,
                    "type": spec.format_spec.input_type,
                    "model_dtype": DTYPE_NAMES[spec.dtype],
                    "storage_dtype": DTYPE_NAMES[spec.storage_dtype],
                    "shape": list(spec.shape),
                    "format": spec.format,
                    "usage": spec.usage,
                })
            elif name in self._camera_inputs:
                inputs.append({"kind": "camera", "name": name, "type": "CameraUBO"})
            else:
                spec = self._buffer_inputs[name]
                inputs.append({
                    "kind": "buffer",
                    "name": name,
                    "type": spec.type,
                    "dtype": DTYPE_NAMES[spec.dtype],
                    "shape": list(spec.shape),
                })
        outputs = []
        for name, spec in self._output_specs.items():
            outputs.append({
                "kind": "image",
                "name": name,
                "type": "image2D",
                "model_dtype": DTYPE_NAMES[spec.dtype],
                "storage_dtype": DTYPE_NAMES[spec.storage_dtype],
                "shape": list(spec.shape),
                "format": spec.format,
                "usage": spec.usage,
            })
        return {"inputs": inputs, "outputs": outputs}

    def _declare_input_name(self, name):
        self._validate_port_name(name)
        if name in self._input_specs or name in self._camera_inputs or name in self._buffer_inputs:
            raise ValueError(f"Duplicate input port: {name} (conflicts with existing declaration)")

    @staticmethod
    def _validate_port_name(name):
        if not isinstance(name, str) or not name.isidentifier() or keyword.iskeyword(name):
            raise ValueError(f"Invalid port name: {name!r}")
        if name in _RESERVED_PORT_NAMES:
            raise ValueError(
                f"Invalid port name: {name!r} is reserved for executor arguments"
            )
