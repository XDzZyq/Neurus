"""C++-facing neural pass runtime over external-memory buffers.

The C++ ``NeuralExecutor`` calls these functions through the embedded Python
runtime with decimal/string arguments. Heavy imports are lazy so importing this
module itself does not load torch or neurus_bridge. Model implementations must
not retain references to the input or output tensors passed to ``execute_into``:
their imported buffers are released as soon as the call returns.
"""

import struct

_PREFERENCES = frozenset({"auto", "cpu", "cuda"})
_BACKENDS = frozenset({"cpu", "cuda"})
_MEMORY_KINDS = frozenset({"opaque", "host"})

_EXECUTOR = None
_EXECUTOR_KEY = None


def _parse_uuid(uuid_hex):
    if not isinstance(uuid_hex, str):
        raise ValueError(
            f"device UUID must be a hexadecimal string, received {type(uuid_hex).__name__}"
        )
    try:
        uuid_bytes = bytes.fromhex(uuid_hex)
    except ValueError as error:
        raise ValueError(f"invalid device UUID: {uuid_hex!r}") from error
    if len(uuid_bytes) != 16:
        raise ValueError(f"device UUID must contain 16 bytes, received {len(uuid_bytes)}")
    return uuid_bytes


def _parse_camera_matrix(value, name):
    if len(value) != 128:
        raise ValueError(
            f"{name}: expected 128 hexadecimal characters, received {len(value)}"
        )
    try:
        matrix_bytes = bytes.fromhex(value)
    except ValueError as error:
        raise ValueError(f"{name}: invalid hexadecimal matrix") from error
    if len(matrix_bytes) != 64:
        raise ValueError(f"{name}: expected 64 bytes, received {len(matrix_bytes)}")
    return struct.unpack("<16f", matrix_bytes)


def _decode_camera(view_proj_hex, view_hex, device):
    if not isinstance(view_proj_hex, str):
        raise ValueError(
            f"camera_view_proj_hex must be a string, received {type(view_proj_hex).__name__}"
        )
    if not isinstance(view_hex, str):
        raise ValueError(
            f"camera_view_hex must be a string, received {type(view_hex).__name__}"
        )
    if not view_proj_hex and not view_hex:
        return None
    if not view_proj_hex or not view_hex:
        raise ValueError("camera matrices must both be empty or both be provided")
    view_proj_values = _parse_camera_matrix(view_proj_hex, "camera_view_proj_hex")
    view_values = _parse_camera_matrix(view_hex, "camera_view_hex")

    import torch
    from .camera import Camera

    def to_matrix(values):
        return (
            torch.tensor(values, dtype=torch.float32)
            .reshape(4, 4)
            .t()
            .contiguous()
            .to(device)
        )

    return Camera(to_matrix(view_proj_values), to_matrix(view_values))


def _parse_int(value, name):
    if isinstance(value, bool):
        raise ValueError(f"{name}: expected a decimal integer, received bool")
    if isinstance(value, int):
        return value
    if not isinstance(value, str):
        raise ValueError(
            f"{name}: expected a decimal integer, received {type(value).__name__}"
        )
    text = value.strip()
    digits = text[1:] if text.startswith(("+", "-")) else text
    if not digits or not digits.isdigit():
        raise ValueError(f"{name}: expected a decimal integer, received {value!r}")
    return int(text)


def _require_positive_int(value, name):
    parsed = _parse_int(value, name)
    if parsed <= 0:
        raise ValueError(f"{name}: expected a positive integer, received {value!r}")
    return parsed


def _validate_preference(preference):
    if not isinstance(preference, str) or preference not in _PREFERENCES:
        raise ValueError(f"invalid backend preference: {preference!r}")


def cuda_device_count():
    """Return the number of CUDA devices torch can consume, as a decimal string.

    The C++ ``NeuralExecutor`` resolves the backend directly through
    Neurus-Bridge; this helper only reports torch's own capability so native
    CUDA availability cannot select a device torch cannot import into.
    """
    try:
        import torch

        if not torch.cuda.is_available():
            return "0"
        return str(int(torch.cuda.device_count()))
    except Exception:
        return "0"


def _validate_image_tensor(tensor, device, shape, port):
    import torch

    if tuple(tensor.shape) != shape:
        raise ValueError(f"{port}: expected shape {shape}, received {tuple(tensor.shape)}")
    if tensor.dtype != torch.float16:
        raise ValueError(f"{port}: expected dtype float16, received {tensor.dtype}")
    if tensor.device != device:
        raise ValueError(f"{port}: expected device {device}, received {tensor.device}")


def _executor_for(source, backend, device_index, device):
    global _EXECUTOR, _EXECUTOR_KEY

    key = (source, backend, device_index)
    if _EXECUTOR is not None and _EXECUTOR_KEY == key:
        return _EXECUTOR

    # Evict the previous entry before building so its model is released on any
    # replacement path, including a failing source.
    _EXECUTOR = None
    _EXECUTOR_KEY = None

    import neurus.render.neural

    pass_globals = {"__name__": "__neurus_neural_pass__"}
    exec(source, pass_globals, pass_globals)
    if "NeuralPass" not in pass_globals:
        raise ValueError("NeuralPass source must define NeuralPass")
    model = pass_globals["NeuralPass"]()
    model.to(device)
    model.eval()
    executor = neurus.render.neural.PassExecutor(model)
    _EXECUTOR = executor
    _EXECUTOR_KEY = key
    return executor


def run(source, backend, device_index, input_handle, input_kind, input_size,
        output_handle, output_kind, output_size, width, height, preference,
        uuid_hex, camera_view_proj_hex="", camera_view_hex=""):
    """Execute one image request using imported external-memory tensors.

    Returns an empty string on success. Any failure raises a Python exception,
    which the C++ runtime converts to ``std::runtime_error``.
    """
    if not isinstance(source, str) or not source:
        raise ValueError("source must be a non-empty Python source string")
    if not isinstance(backend, str) or backend not in _BACKENDS:
        raise ValueError(f"invalid backend: {backend!r}")
    _validate_preference(preference)
    if not isinstance(input_kind, str) or input_kind not in _MEMORY_KINDS:
        raise ValueError(f"invalid input memory kind: {input_kind!r}")
    if not isinstance(output_kind, str) or output_kind not in _MEMORY_KINDS:
        raise ValueError(f"invalid output memory kind: {output_kind!r}")

    device_index_value = _parse_int(device_index, "device_index")
    if backend == "cpu" and device_index_value != 0:
        raise ValueError(f"CPU backend requires device_index 0, received {device_index!r}")
    if backend == "cuda" and device_index_value < 0:
        raise ValueError(
            f"CUDA backend requires a nonnegative device_index, received {device_index!r}"
        )
    input_handle_value = _require_positive_int(input_handle, "input_handle")
    input_size_value = _require_positive_int(input_size, "input_size")
    output_handle_value = _require_positive_int(output_handle, "output_handle")
    output_size_value = _require_positive_int(output_size, "output_size")
    width_value = _require_positive_int(width, "width")
    height_value = _require_positive_int(height, "height")

    if backend == "cuda":
        if device_index_value < 0:
            raise ValueError(
                f"CUDA backend requires a nonnegative device_index, received {device_index!r}"
            )
        if input_kind != "opaque" or output_kind != "opaque":
            raise ValueError("CUDA backend requires opaque external-memory handles")
    else:
        if input_kind != "host" or output_kind != "host":
            raise ValueError("CPU backend requires host-pointer external-memory views")

    uuid_bytes = _parse_uuid(uuid_hex)

    import torch
    import neurus_bridge

    selection = neurus_bridge.select_backend(backend, uuid_bytes)
    if selection is None:
        raise RuntimeError(
            f"no external-memory backend available for {backend!r} and device {uuid_hex}"
        )
    if selection.name != backend:
        raise RuntimeError(
            f"bridge selected {selection.name!r} for requested backend {backend!r}"
        )
    if backend == "cuda":
        selection_device = _parse_int(
            getattr(selection, "device_index", None), "selection device_index"
        )
        if selection_device != device_index_value:
            raise RuntimeError(
                f"bridge selected CUDA device {selection_device}, "
                f"expected {device_index_value}"
            )
        if not torch.cuda.is_available():
            raise RuntimeError(f"CUDA is unavailable for device {device_index_value}")
        device_count = torch.cuda.device_count()
        if not 0 <= device_index_value < device_count:
            raise RuntimeError(
                f"CUDA device {device_index_value} is out of range for "
                f"{device_count} visible device(s)"
            )
        device = torch.device("cuda", device_index_value)
    else:
        device = torch.device("cpu")

    shape = (height_value, width_value, 4)
    try:
        camera = _decode_camera(camera_view_proj_hex, camera_view_hex, device)
        input_buffer = selection.import_external_memory(
            input_handle_value, input_size_value, shape, "float16", input_kind
        )
        output_buffer = selection.import_external_memory(
            output_handle_value, output_size_value, shape, "float16", output_kind
        )
        input_tensor = torch.from_dlpack(input_buffer)
        output_tensor = torch.from_dlpack(output_buffer)
        _validate_image_tensor(input_tensor, device, shape, "image")
        _validate_image_tensor(output_tensor, device, shape, "outputImage")
        executor = _executor_for(source, backend, device_index_value, device)
        if camera is None:
            executor.execute_into(
                outputs={"outputImage": output_tensor},
                image=input_tensor,
            )
        else:
            executor.execute_into(
                outputs={"outputImage": output_tensor},
                image=input_tensor,
                camera=camera,
            )
    finally:
        # Drain queued accelerator work before the imported tensors above are
        # released, on both the success and exception paths.
        selection.synchronize()
    return ""
