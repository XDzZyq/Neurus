"""C++-facing neural pass runtime over pre-imported DLPack producers.

The C++ ``NeuralExecutor`` resolves the backend, imports the external-memory
buffers through Neurus-Bridge, and dispatches the pass source, a JSON port
layout and ordered DLPack producers (inputs in manifest order, then outputs) to
``run``. ``describe`` instantiates a pass source in isolation to extract its
ordered port manifest without running ``forward``. This module wraps producers
with Torch, converts image inputs and outputs only when model/storage dtypes
differ, moves camera buffers to the selected backend device, loads and caches
the model, and executes it into the output buffers. Heavy imports are lazy so
importing this module itself does not load torch. Model implementations must
not retain references to the input or output tensors passed to ``execute_into``:
their imported buffers are released as soon as the call returns.
"""

import json

_BACKENDS = frozenset({"cpu", "cuda"})
_INPUT_KINDS = frozenset({"image", "camera", "buffer"})

_EXECUTOR = None
_EXECUTOR_KEY = None


def _validate_source(source):
    if not isinstance(source, str) or not source:
        raise ValueError("source must be a non-empty Python source string")


def _instantiate_pass(source):
    import neurus.render.neural

    pass_globals = {"__name__": "__neurus_neural_pass__"}
    exec(source, pass_globals, pass_globals)
    if "NeuralPass" not in pass_globals:
        raise ValueError("NeuralPass source must define NeuralPass")
    pass_class = pass_globals["NeuralPass"]
    if not isinstance(pass_class, type) or not issubclass(
        pass_class, neurus.render.neural.Pass
    ):
        raise TypeError("NeuralPass must be a subclass of neurus.render.neural.Pass")
    return pass_class()


def _decode_camera(producer, device, name):
    if producer is None:
        raise ValueError(f"{name}: missing DLPack producer")

    import torch
    from .camera import Camera

    raw = torch.from_dlpack(producer).to(device)
    if tuple(raw.shape) != (2, 4, 4):
        raise ValueError(f"{name}: expected shape (2, 4, 4), received {tuple(raw.shape)}")
    if raw.dtype != torch.float32:
        raise ValueError(f"{name}: expected dtype float32, received {raw.dtype}")
    if raw.device != device:
        raise ValueError(f"{name}: expected device {device}, received {raw.device}")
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


def _resolve_dtype(torch, value, port):
    if not isinstance(value, str) or not value:
        raise ValueError(f"{port}: expected a dtype name, received {value!r}")
    dtype = getattr(torch, value, None)
    if not isinstance(dtype, torch.dtype):
        raise ValueError(f"{port}: unsupported dtype {value!r}")
    return dtype


def _parse_layout(port_layout, torch):
    if not isinstance(port_layout, str) or not port_layout:
        raise ValueError("port_layout must be a non-empty JSON string")
    try:
        layout = json.loads(port_layout)
    except ValueError as error:
        raise ValueError(f"port_layout: invalid JSON: {error}") from error
    if not isinstance(layout, dict) or set(layout) != {"inputs", "outputs"}:
        raise ValueError("port_layout: expected an object with 'inputs' and 'outputs'")
    raw_inputs = layout["inputs"]
    raw_outputs = layout["outputs"]
    if not isinstance(raw_inputs, list) or not isinstance(raw_outputs, list):
        raise ValueError("port_layout: 'inputs' and 'outputs' must be arrays")

    inputs = []
    seen_inputs = set()
    for index, entry in enumerate(raw_inputs):
        if not isinstance(entry, dict):
            raise ValueError(f"port_layout: input {index} must be an object")
        name = entry.get("name")
        if not isinstance(name, str) or not name:
            raise ValueError(f"port_layout: input {index} requires a non-empty name")
        if name in seen_inputs:
            raise ValueError(f"port_layout: duplicate input name {name!r}")
        seen_inputs.add(name)
        kind = entry.get("kind")
        if kind not in _INPUT_KINDS:
            raise ValueError(f"port_layout: input {name!r} has invalid kind {kind!r}")
        if kind == "camera":
            model_dtype = None
        else:
            if "model_dtype" not in entry:
                raise ValueError(f"port_layout: input {name!r} requires model_dtype")
            model_dtype = _resolve_dtype(
                torch, entry["model_dtype"], f"port_layout: input {name!r} model_dtype"
            )
        inputs.append({"name": name, "kind": kind, "model_dtype": model_dtype})

    outputs = []
    seen_outputs = set()
    for index, entry in enumerate(raw_outputs):
        if not isinstance(entry, dict):
            raise ValueError(f"port_layout: output {index} must be an object")
        name = entry.get("name")
        if not isinstance(name, str) or not name:
            raise ValueError(f"port_layout: output {index} requires a non-empty name")
        if name in seen_outputs:
            raise ValueError(f"port_layout: duplicate output name {name!r}")
        seen_outputs.add(name)
        if "kind" in entry and entry["kind"] != "image":
            raise ValueError(
                f"port_layout: output {name!r} has invalid kind {entry['kind']!r}"
            )
        if "model_dtype" not in entry:
            raise ValueError(f"port_layout: output {name!r} requires model_dtype")
        model_dtype = _resolve_dtype(
            torch, entry["model_dtype"], f"port_layout: output {name!r} model_dtype"
        )
        if "storage_dtype" not in entry:
            raise ValueError(f"port_layout: output {name!r} requires storage_dtype")
        storage_dtype = _resolve_dtype(
            torch,
            entry["storage_dtype"],
            f"port_layout: output {name!r} storage_dtype",
        )
        outputs.append(
            {
                "name": name,
                "model_dtype": model_dtype,
                "storage_dtype": storage_dtype,
            }
        )

    return {"inputs": inputs, "outputs": outputs}


def describe(source):
    """Return a pass source's ordered port manifest as JSON."""
    _validate_source(source)
    model = _instantiate_pass(source)
    return json.dumps(model.describe_ports())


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

    model = _instantiate_pass(source)
    model.to(device)
    model.eval()
    executor = neurus.render.neural.PassExecutor(model)
    _EXECUTOR = executor
    _EXECUTOR_KEY = key
    return executor


def run(source, backend, device_index, port_layout, *producers):
    """Execute one neural request over ordered pre-imported DLPack producers.

    ``port_layout`` is JSON describing ordered inputs (``name``, ``kind``,
    ``model_dtype``) followed by outputs (``name``, ``model_dtype``,
    ``storage_dtype``); ``producers`` matches that order. Image inputs and
    outputs are converted only when their dtype differs from the requested
    model/storage dtype. Buffer inputs are passed in their storage layout
    without dtype conversion. Camera producers are always moved to ``device``
    and decoded into ``Camera`` instances. C++ owns backend selection,
    external-memory import and synchronization.
    """
    _validate_source(source)
    if not isinstance(backend, str) or backend not in _BACKENDS:
        raise ValueError(f"invalid backend: {backend!r}")

    device_index_value = _parse_int(device_index, "device_index")
    if backend == "cpu" and device_index_value != 0:
        raise ValueError(f"CPU backend requires device_index 0, received {device_index!r}")
    if backend == "cuda" and device_index_value < 0:
        raise ValueError(
            f"CUDA backend requires a nonnegative device_index, received {device_index!r}"
        )

    import torch

    layout = _parse_layout(port_layout, torch)
    inputs = layout["inputs"]
    outputs = layout["outputs"]
    expected_producers = len(inputs) + len(outputs)
    if len(producers) != expected_producers:
        raise ValueError(
            f"producers: expected {expected_producers} DLPack producers "
            f"({len(inputs)} inputs and {len(outputs)} outputs), received {len(producers)}"
        )

    device = torch.device("cpu") if backend == "cpu" else torch.device("cuda", device_index_value)
    input_values = {}
    producer_index = 0
    for entry in inputs:
        producer = producers[producer_index]
        producer_index += 1
        name = entry["name"]
        kind = entry["kind"]
        if kind == "camera":
            input_values[name] = _decode_camera(producer, device, name)
            continue
        tensor = torch.from_dlpack(producer)
        if tensor.device != device:
            raise ValueError(f"{name}: expected device {device}, received {tensor.device}")
        if kind == "image":
            model_dtype = entry["model_dtype"]
            if tensor.dtype != model_dtype:
                tensor = tensor.to(model_dtype)
        input_values[name] = tensor

    targets = {}
    output_storage_dtypes = {}
    for entry in outputs:
        producer = producers[producer_index]
        producer_index += 1
        name = entry["name"]
        tensor = torch.from_dlpack(producer)
        if tensor.device != device:
            raise ValueError(f"{name}: expected device {device}, received {tensor.device}")
        expected_dtype = entry["storage_dtype"]
        if tensor.dtype != expected_dtype:
            raise ValueError(
                f"{name}: expected dtype {expected_dtype}, received {tensor.dtype}"
            )
        targets[name] = tensor
        output_storage_dtypes[name] = expected_dtype

    executor = _executor_for(source, backend, device_index_value, device)
    executor.execute_into(
        outputs=targets,
        output_storage_dtypes=output_storage_dtypes,
        **input_values,
    )
    return ""
