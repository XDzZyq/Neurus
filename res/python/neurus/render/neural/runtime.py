"""C++-facing neural pass runtime over pre-imported DLPack producers.

The C++ ``NeuralExecutor`` resolves the backend, imports the external-memory
buffers through Neurus-Bridge, and passes DLPack producers for the image
buffers and an optional CPU camera buffer to ``run``. This module wraps those
producers with Torch, moves the camera to the selected backend device, loads and
caches the model, and executes it into the output buffer. Heavy imports are lazy
so importing this module itself does not load torch. Model implementations must
not retain references to the input or output tensors passed to ``execute_into``:
their imported buffers are released as soon as the call returns.
"""

_BACKENDS = frozenset({"cpu", "cuda"})

_EXECUTOR = None
_EXECUTOR_KEY = None


def _decode_camera(producer, device):
    if producer is None:
        return None

    import torch
    from .camera import Camera

    raw = torch.from_dlpack(producer).to(device)
    if tuple(raw.shape) != (2, 4, 4):
        raise ValueError(f"camera: expected shape (2, 4, 4), received {tuple(raw.shape)}")
    if raw.dtype != torch.float32:
        raise ValueError(f"camera: expected dtype float32, received {raw.dtype}")
    if raw.device != device:
        raise ValueError(f"camera: expected device {device}, received {raw.device}")
    return Camera(raw[0].t(), raw[1].t())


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


def run(source, backend, device_index, width, height,
        input_producer, output_producer, camera_producer=None):
    """Execute one image request over pre-imported DLPack producers.

    ``input_producer``, ``output_producer`` and optional ``camera_producer`` are
    DLPack capsules or objects implementing the DLPack protocol. The camera
    producer is always a CPU buffer from C++ and is moved to ``device`` so it
    matches the selected backend. C++ owns backend selection, external-memory
    import and synchronization.
    """
    if not isinstance(source, str) or not source:
        raise ValueError("source must be a non-empty Python source string")
    if not isinstance(backend, str) or backend not in _BACKENDS:
        raise ValueError(f"invalid backend: {backend!r}")

    device_index_value = _parse_int(device_index, "device_index")
    if backend == "cpu" and device_index_value != 0:
        raise ValueError(f"CPU backend requires device_index 0, received {device_index!r}")
    if backend == "cuda" and device_index_value < 0:
        raise ValueError(
            f"CUDA backend requires a nonnegative device_index, received {device_index!r}"
        )
    width_value = _require_positive_int(width, "width")
    height_value = _require_positive_int(height, "height")

    import torch

    device = torch.device("cpu") if backend == "cpu" else torch.device("cuda", device_index_value)
    camera = _decode_camera(camera_producer, device)
    shape = (height_value, width_value, 4)
    input_tensor = torch.from_dlpack(input_producer)
    output_tensor = torch.from_dlpack(output_producer)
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
    return ""
