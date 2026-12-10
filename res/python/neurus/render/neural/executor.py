"""Synchronous CPU reference executor. No Vulkan or GPU execution is implied."""

from collections.abc import Mapping

import torch

from neurus_bridge import NeurusBridge
from .pass_module import Pass
from .specs import DTYPES


class PassExecutor:
    """Validate around nn.Module.__call__ and copy results to owned CPU storage.

    Inference only. Each invocation returns independent output storage so a later
    frame cannot overwrite a retained result. Callers may reuse input buffers.
    Execution is synchronous and instances are not intended for concurrent use.
    Module train/eval mode is left to the caller; inference_mode controls autograd.
    """

    def __init__(self, module: Pass, bridge=None):
        if not isinstance(module, Pass):
            raise TypeError("PassExecutor requires a neurus.render.neural.Pass")
        self.module = module
        self.bridge = NeurusBridge() if bridge is None else bridge

    def execute(self, **inputs):
        input_specs = dict(self.module.input_specs)
        output_specs = dict(self.module.output_specs)
        if not output_specs:
            raise ValueError("Pass must declare at least one output")
        self._check_names(inputs, input_specs, "input")
        for name, tensor in (*self.module.named_parameters(), *self.module.named_buffers()):
            if tensor.device.type != "cpu":
                raise ValueError(f"Model state {name!r} must be on cpu, received {tensor.device}")

        tensors = {}
        symbols = {}
        for name, value in inputs.items():
            if not isinstance(value, torch.Tensor):
                if not hasattr(value, "__dlpack__") or not hasattr(value, "__dlpack_device__"):
                    raise TypeError(f"input {name}: expected a tensor or DLPack producer")
                if tuple(value.__dlpack_device__()) != (1, 0):
                    raise ValueError(f"input {name}: expected a CPU DLPack producer")
                value = torch.from_dlpack(value)
            input_specs[name].validate(value, symbols, f"input {name}")
            tensors[name] = value

        with torch.inference_mode():
            # Invoke the module, not forward directly: pre/post hooks remain active.
            outputs = self.module(**tensors)
            if isinstance(outputs, torch.Tensor) and len(output_specs) == 1:
                outputs = {next(iter(output_specs)): outputs}
            if not isinstance(outputs, Mapping):
                raise TypeError("Return one tensor for one output, or a mapping of output names to tensors")
            self._check_names(outputs, output_specs, "output")
            # Validate every output before allocating or publishing any result.
            for name, spec in output_specs.items():
                spec.validate(outputs[name], symbols, f"output {name}")

            published = {}
            for name, spec in output_specs.items():
                buffer = self.bridge.allocate(tuple(outputs[name].shape), DTYPES[spec.dtype])
                torch.from_dlpack(buffer).copy_(outputs[name])
                published[name] = buffer
            return published

    @staticmethod
    def _check_names(values, specs, direction):
        missing = set(specs) - set(values)
        extra = set(values) - set(specs)
        if missing or extra:
            raise ValueError(f"Invalid {direction} ports: missing={sorted(missing)}, extra={sorted(extra, key=str)}")
