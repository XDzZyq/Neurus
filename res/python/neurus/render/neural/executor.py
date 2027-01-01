"""Synchronous neural pass execution and tensor contract validation."""

from collections.abc import Mapping

import torch

from neurus_bridge import NeurusBridge
from .camera import Camera
from .pass_module import Pass
from .specs import DTYPES, DTYPE_NAMES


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

    def execute(self, **inputs):
        input_specs = dict(self.module.input_specs)
        buffer_specs = dict(self.module.buffer_inputs)
        camera_names = self.module.camera_inputs
        output_specs = dict(self.module.output_specs)
        if not output_specs:
            raise ValueError("Pass must declare at least one output")
        self._check_input_names(inputs, input_specs, buffer_specs, camera_names)
        device = torch.device("cpu")
        self._check_model_state(device)

        call_inputs = {}
        symbols = {}
        for name, value in inputs.items():
            if name in camera_names:
                self._validate_camera(name, value, device)
                call_inputs[name] = value
                continue
            if not isinstance(value, torch.Tensor):
                if not hasattr(value, "__dlpack__") or not hasattr(value, "__dlpack_device__"):
                    raise TypeError(f"input {name}: expected a tensor or DLPack producer")
                if tuple(value.__dlpack_device__()) != (1, 0):
                    raise ValueError(f"input {name}: expected a CPU DLPack producer")
                value = torch.from_dlpack(value)
            if name in input_specs:
                input_specs[name].validate(value, symbols, f"input {name}", device)
            else:
                buffer_specs[name].validate(value, symbols, f"input {name}", device)
            call_inputs[name] = value

        with torch.inference_mode():
            # Invoke the module, not forward directly: pre/post hooks remain active.
            outputs = self.module(**call_inputs)
            if isinstance(outputs, torch.Tensor) and len(output_specs) == 1:
                outputs = {next(iter(output_specs)): outputs}
            if not isinstance(outputs, Mapping):
                raise TypeError("Return one tensor for one output, or a mapping of output names to tensors")
            self._check_names(outputs, output_specs, "output")
            # Validate every output before allocating or publishing any result.
            for name, spec in output_specs.items():
                spec.validate(outputs[name], symbols, f"output {name}", device)

            published = {}
            for name, spec in output_specs.items():
                dtype_name = DTYPES.get(spec.dtype)
                if dtype_name is None:
                    raise ValueError(
                        f"output {name}: dtype {spec.dtype} cannot be allocated by the bridge; "
                        "use execute_into with caller-provided storage"
                    )
                buffer = self.bridge.allocate(tuple(outputs[name].shape), dtype_name)
                torch.from_dlpack(buffer).copy_(outputs[name])
                published[name] = buffer
            return published

    def execute_into(self, *, outputs, output_storage_dtypes=None, **inputs):
        """Run on the device of external DLPack buffers and fill supplied outputs."""
        input_specs = dict(self.module.input_specs)
        buffer_specs = dict(self.module.buffer_inputs)
        camera_names = self.module.camera_inputs
        output_specs = dict(self.module.output_specs)
        self._check_input_names(inputs, input_specs, buffer_specs, camera_names)
        self._check_names(outputs, output_specs, "output")
        if not output_specs:
            raise ValueError("Pass must declare at least one output")
        storage_dtypes = None
        if output_storage_dtypes is not None:
            storage_dtypes = self._resolve_storage_dtypes(output_storage_dtypes, output_specs)

        call_inputs = {}
        tensors = {}
        for name, value in inputs.items():
            if name in camera_names:
                call_inputs[name] = value
                continue
            tensor = self._as_tensor(value, "input", name)
            tensors[name] = tensor
            call_inputs[name] = tensor
        targets = {
            name: self._as_tensor(value, "output", name)
            for name, value in outputs.items()
        }
        device = next(iter((*tensors.values(), *targets.values()))).device
        if any(t.device != device for t in (*tensors.values(), *targets.values())):
            raise ValueError("NeuralPass inputs and outputs must use one device")
        self._check_model_state(device)

        symbols = {}
        for name, tensor in tensors.items():
            if name in input_specs:
                input_specs[name].validate(tensor, symbols, f"input {name}", device)
            else:
                buffer_specs[name].validate(tensor, symbols, f"input {name}", device)
        for name in sorted(camera_names):
            self._validate_camera(name, call_inputs[name], device)
        for name, target in targets.items():
            if storage_dtypes is None:
                output_specs[name].validate(target, symbols, f"output {name}", device)
            else:
                output_specs[name].validate_shape(target, symbols, f"output {name}", device)
                expected = storage_dtypes[name]
                if target.dtype != expected:
                    raise ValueError(
                        f"output {name}: expected storage dtype {expected}, received {target.dtype}"
                    )

        with torch.inference_mode():
            result = self.module(**call_inputs)
            if isinstance(result, torch.Tensor) and len(output_specs) == 1:
                result = {next(iter(output_specs)): result}
            if not isinstance(result, Mapping):
                raise TypeError("Return one tensor for one output, or a mapping of output names to tensors")
            self._check_names(result, output_specs, "output")
            for name, spec in output_specs.items():
                spec.validate(result[name], symbols, f"output {name}", device)
            for name, target in targets.items():
                value = result[name]
                if value.dtype != target.dtype:
                    value = value.to(target.dtype)
                target.copy_(value)

    @staticmethod
    def _as_tensor(value, direction, name):
        if isinstance(value, torch.Tensor):
            return value
        if not hasattr(value, "__dlpack__") or not hasattr(value, "__dlpack_device__"):
            raise TypeError(f"{direction} {name}: expected a tensor or DLPack producer")
        return torch.from_dlpack(value)

    @staticmethod
    def _resolve_storage_dtypes(output_storage_dtypes, output_specs):
        if not isinstance(output_storage_dtypes, Mapping):
            raise TypeError("output_storage_dtypes must be a mapping of output names to dtypes")
        PassExecutor._check_names(output_storage_dtypes, output_specs, "output storage dtype")
        resolved = {}
        for name, value in output_storage_dtypes.items():
            if isinstance(value, torch.dtype):
                dtype = value
            elif isinstance(value, str):
                dtype = next((d for d, n in DTYPE_NAMES.items() if n == value), None)
                if dtype is None:
                    raise ValueError(f"Unsupported output storage dtype: {value!r}")
            else:
                raise TypeError(
                    f"output storage dtype {name}: expected torch.dtype or name, "
                    f"received {type(value).__name__}"
                )
            if dtype not in DTYPE_NAMES:
                raise ValueError(f"Unsupported output storage dtype: {dtype}")
            resolved[name] = dtype
        return resolved

    @staticmethod
    def _validate_camera(name, camera, device):
        if not isinstance(camera, Camera):
            raise TypeError(
                f"camera {name}: expected Camera, received {type(camera).__name__}"
            )
        for matrix_name in ("view_proj", "view"):
            matrix = getattr(camera, matrix_name, None)
            if not isinstance(matrix, torch.Tensor):
                raise TypeError(
                    f"camera {name} {matrix_name}: expected torch.Tensor, "
                    f"received {type(matrix).__name__}"
                )
            if tuple(matrix.shape) != (4, 4):
                raise ValueError(
                    f"camera {name} {matrix_name}: expected shape (4, 4), "
                    f"received {tuple(matrix.shape)}"
                )
            if matrix.dtype != torch.float32:
                raise ValueError(
                    f"camera {name} {matrix_name}: expected dtype float32, received {matrix.dtype}"
                )
            if matrix.device != device:
                raise ValueError(
                    f"camera {name} {matrix_name}: expected device {device}, received {matrix.device}"
                )

    def _check_model_state(self, device):
        for name, tensor in (*self.module.named_parameters(), *self.module.named_buffers()):
            if tensor.device != device:
                raise ValueError(f"Model state {name!r} must be on {device}, received {tensor.device}")

    @staticmethod
    def _check_input_names(values, input_specs, buffer_specs, camera_names):
        expected = set(input_specs) | set(buffer_specs) | set(camera_names)
        keys = set(values)
        missing = expected - keys
        extra = keys - expected
        missing_cameras = missing & set(camera_names)
        if missing_cameras:
            raise ValueError(f"missing camera input: {', '.join(sorted(missing_cameras))}")
        extra_cameras = sorted(
            (name for name in extra if isinstance(values[name], Camera)), key=str
        )
        if extra_cameras:
            raise ValueError(
                f"camera input not declared: {', '.join(map(str, extra_cameras))}"
            )
        if missing or extra:
            raise ValueError(
                f"Invalid input ports: missing={sorted(missing)}, extra={sorted(extra, key=str)}"
            )

    @staticmethod
    def _check_names(values, specs, direction):
        missing = set(specs) - set(values)
        extra = set(values) - set(specs)
        if missing or extra:
            raise ValueError(f"Invalid {direction} ports: missing={sorted(missing)}, extra={sorted(extra, key=str)}")
