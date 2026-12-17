"""Synchronous neural pass execution and tensor contract validation."""

from collections.abc import Mapping

import torch

from neurus_bridge import NeurusBridge
from .camera import Camera
from .pass_module import Pass
from .specs import DTYPES


class PassExecutor:
    """Validate around nn.Module.__call__ and copy results to owned storage.

    Inference only. ``execute`` returns independent output storage; ``execute_into``
    fills caller-provided buffers. Callers may reuse input buffers.
    Execution is synchronous and instances are not intended for concurrent use.
    Module train/eval mode is left to the caller; inference_mode controls autograd.
    """

    def __init__(self, module: Pass, bridge=None):
        if not isinstance(module, Pass):
            raise TypeError("PassExecutor requires a neurus.render.neural.Pass")
        self.module = module
        self.bridge = NeurusBridge() if bridge is None else bridge

    def execute(self, camera=None, **inputs):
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
        has_camera = self._validate_camera(camera, torch.device("cpu"))

        with torch.inference_mode():
            # Invoke the module, not forward directly: pre/post hooks remain active.
            if has_camera:
                outputs = self.module(**tensors, camera=camera)
            else:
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

    def execute_into(self, *, outputs, camera=None, **inputs):
        """Run on the device of external DLPack buffers and fill supplied outputs."""
        input_specs = dict(self.module.input_specs)
        output_specs = dict(self.module.output_specs)
        self._check_names(inputs, input_specs, "input")
        self._check_names(outputs, output_specs, "output")
        if not output_specs:
            raise ValueError("Pass must declare at least one output")
        tensors = {name: torch.from_dlpack(value) if not isinstance(value, torch.Tensor)
                   else value for name, value in inputs.items()}
        targets = {name: torch.from_dlpack(value) if not isinstance(value, torch.Tensor)
                   else value for name, value in outputs.items()}
        device = next(iter((*tensors.values(), *targets.values()))).device
        if any(t.device != device for t in (*tensors.values(), *targets.values())):
            raise ValueError("NeuralPass inputs and outputs must use one device")
        for name, tensor in (*self.module.named_parameters(), *self.module.named_buffers()):
            if tensor.device != device:
                raise ValueError(f"Model state {name!r} must be on {device}, received {tensor.device}")
        symbols = {}
        for name, tensor in tensors.items():
            input_specs[name].validate(tensor, symbols, f"input {name}", device)
        for name, tensor in targets.items():
            output_specs[name].validate(tensor, symbols, f"output {name}", device)
        has_camera = self._validate_camera(camera, device)
        with torch.inference_mode():
            if has_camera:
                result = self.module(**tensors, camera=camera)
            else:
                result = self.module(**tensors)
            if isinstance(result, torch.Tensor) and len(output_specs) == 1:
                result = {next(iter(output_specs)): result}
            if not isinstance(result, Mapping):
                raise TypeError("Return one tensor for one output, or a mapping of output names to tensors")
            self._check_names(result, output_specs, "output")
            for name, spec in output_specs.items():
                spec.validate(result[name], symbols, f"output {name}", device)
            for name, target in targets.items():
                target.copy_(result[name])

    def _validate_camera(self, camera, device):
        if "camera" in self.module.camera_inputs:
            if camera is None:
                raise ValueError("missing camera input")
            if not isinstance(camera, Camera):
                raise TypeError(
                    f"camera input: expected Camera, received {type(camera).__name__}"
                )
            for name in ("view_proj", "view"):
                matrix = getattr(camera, name, None)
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
                if matrix.device != device:
                    raise ValueError(
                        f"camera {name}: expected device {device}, received {matrix.device}"
                    )
            return True
        if camera is not None:
            raise ValueError("camera input not declared")
        return False

    @staticmethod
    def _check_names(values, specs, direction):
        missing = set(specs) - set(values)
        extra = set(values) - set(specs)
        if missing or extra:
            raise ValueError(f"Invalid {direction} ports: missing={sorted(missing)}, extra={sorted(extra, key=str)}")
