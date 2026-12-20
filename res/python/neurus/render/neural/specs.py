"""Tensor metadata contracts; symbolic dimensions are shared within an invocation."""

from dataclasses import dataclass

import torch


def _bridge_dtype_names():
    names = {
        torch.float16: "float16",
        torch.float32: "float32",
        torch.float64: "float64",
        torch.bfloat16: "bfloat16",
        torch.int32: "int32",
        torch.int64: "int64",
        torch.uint8: "uint8",
        torch.bool: "bool",
    }
    for attribute in ("uint32",):
        dtype = getattr(torch, attribute, None)
        if isinstance(dtype, torch.dtype):
            names[dtype] = attribute
    return names


# Bridge-supported allocation dtypes (``execute`` output buffers).
DTYPES = _bridge_dtype_names()

# Dtypes the native Bridge understands; buffer declarations are restricted to them.
BRIDGE_DTYPES = frozenset(DTYPES)


def _standard_dtype_names():
    names = {
        torch.float16: "float16",
        torch.bfloat16: "bfloat16",
        torch.float32: "float32",
        torch.float64: "float64",
        torch.int8: "int8",
        torch.int16: "int16",
        torch.int32: "int32",
        torch.int64: "int64",
        torch.uint8: "uint8",
        torch.bool: "bool",
    }
    for attribute in ("uint16", "uint32", "uint64", "complex64", "complex128"):
        dtype = getattr(torch, attribute, None)
        if isinstance(dtype, torch.dtype):
            names[dtype] = attribute
    return names


# Standard dense Torch dtypes accepted for model-facing tensor values.
DTYPE_NAMES = _standard_dtype_names()

IMAGE_USAGES = ("color_sampled", "storage_sampled", "depth_sampled")


@dataclass(frozen=True)
class ImageFormatSpec:
    name: str
    storage_dtype: torch.dtype
    channels: int
    input_type: str
    default_usage: str


IMAGE_FORMATS = {
    "rgba16f": ImageFormatSpec("rgba16f", torch.float16, 4, "sampler2D", "storage_sampled"),
    "rgba8unorm": ImageFormatSpec("rgba8unorm", torch.uint8, 4, "sampler2D", "storage_sampled"),
    "rgba8srgb": ImageFormatSpec("rgba8srgb", torch.uint8, 4, "sampler2D", "color_sampled"),
    "r8unorm": ImageFormatSpec("r8unorm", torch.uint8, 1, "sampler2D", "storage_sampled"),
    "r32uint": ImageFormatSpec("r32uint", torch.uint32, 1, "usampler2D", "storage_sampled"),
    "r32sfloat": ImageFormatSpec("r32sfloat", torch.float32, 1, "sampler2D", "storage_sampled"),
    "d32sfloat": ImageFormatSpec("d32sfloat", torch.float32, 1, "sampler2D", "depth_sampled"),
}

_INFERRED_FORMATS = {
    (torch.float16, 4): "rgba16f",
    (torch.uint8, 4): "rgba8unorm",
    (torch.uint8, 1): "r8unorm",
    (torch.uint32, 1): "r32uint",
    (torch.float32, 1): "r32sfloat",
}


def _validate_shape(shape):
    shape = tuple(shape)
    if len(shape) > 32:
        raise ValueError("Tensor rank must not exceed 32")
    for dimension in shape:
        if type(dimension) is int and dimension >= 0:
            continue
        if isinstance(dimension, str) and dimension.isidentifier():
            continue
        raise ValueError(f"Invalid dimension: {dimension!r}; use a nonnegative integer or symbol")
    return shape


def _validate_tensor_structure(tensor, shape, symbols, port, device):
    if not isinstance(tensor, torch.Tensor):
        raise TypeError(f"{port}: expected torch.Tensor, received {type(tensor).__name__}")
    if tensor.layout != torch.strided or tensor.is_quantized:
        raise ValueError(f"{port}: expected a dense strided tensor")
    if tensor.device != device:
        raise ValueError(f"{port}: expected device {device}, received {tensor.device}")
    if tensor.ndim != len(shape):
        raise ValueError(f"{port}: expected shape {shape}, received {tuple(tensor.shape)}")
    for axis, (expected, actual) in enumerate(zip(shape, tensor.shape)):
        if isinstance(expected, str):
            expected = symbols.setdefault(expected, actual)
        if expected != actual:
            raise ValueError(
                f"{port}: expected shape {shape} with {symbols}, "
                f"received {tuple(tensor.shape)} (axis {axis})"
            )


def _dtype_name(dtype):
    if not isinstance(dtype, torch.dtype) or dtype not in DTYPE_NAMES:
        raise ValueError(f"Unsupported dtype: {dtype}")
    return DTYPE_NAMES[dtype]


@dataclass(frozen=True)
class TensorSpec:
    shape: tuple[int | str, ...]
    dtype: torch.dtype | None = None
    format: str | None = None
    usage: str | None = None

    def __post_init__(self):
        shape = _validate_shape(self.shape)
        object.__setattr__(self, "shape", shape)
        if self.dtype is not None:
            _dtype_name(self.dtype)

        format_name = self.format
        if format_name is None:
            if len(shape) != 3 or type(shape[-1]) is not int:
                raise ValueError(
                    f"Cannot infer image format from shape {shape} and dtype {self.dtype}; specify format"
                )
            format_name = _INFERRED_FORMATS.get((self.dtype, shape[-1]))
            if format_name is None:
                raise ValueError(
                    f"Cannot infer image format from shape {shape} and dtype {self.dtype}; specify format"
                )
        elif not isinstance(format_name, str) or format_name not in IMAGE_FORMATS:
            raise ValueError(f"Unsupported image format: {format_name!r}")
        format_spec = IMAGE_FORMATS[format_name]

        dtype = format_spec.storage_dtype if self.dtype is None else self.dtype
        _dtype_name(dtype)
        if len(shape) != 3:
            raise ValueError(f"Image shape must be (H, W, channels), received {shape!r}")
        if type(shape[-1]) is not int or shape[-1] != format_spec.channels:
            raise ValueError(
                f"Image shape {shape} channels must match format {format_name} ({format_spec.channels})"
            )

        usage = format_spec.default_usage if self.usage is None else self.usage
        if not isinstance(usage, str) or usage not in IMAGE_USAGES:
            raise ValueError(f"Unsupported image usage: {usage!r}")
        if (format_name == "d32sfloat") != (usage == "depth_sampled"):
            raise ValueError(f"usage {usage!r} is incompatible with format {format_name}")

        object.__setattr__(self, "format", format_name)
        object.__setattr__(self, "dtype", dtype)
        object.__setattr__(self, "usage", usage)

    @property
    def format_spec(self) -> ImageFormatSpec:
        return IMAGE_FORMATS[self.format]

    @property
    def storage_dtype(self) -> torch.dtype:
        return self.format_spec.storage_dtype

    @property
    def channels(self) -> int:
        return self.format_spec.channels

    def validate(self, tensor: torch.Tensor, symbols: dict[str, int], port: str,
                 device: torch.device = torch.device("cpu")):
        if not isinstance(tensor, torch.Tensor):
            raise TypeError(f"{port}: expected torch.Tensor, received {type(tensor).__name__}")
        if tensor.dtype != self.dtype:
            raise ValueError(f"{port}: expected dtype {self.dtype}, received {tensor.dtype}")
        _validate_tensor_structure(tensor, self.shape, symbols, port, device)

    def validate_shape(self, tensor: torch.Tensor, symbols: dict[str, int], port: str,
                       device: torch.device = torch.device("cpu")):
        _validate_tensor_structure(tensor, self.shape, symbols, port, device)


@dataclass(frozen=True)
class BufferSpec:
    type: str
    shape: tuple[int | str, ...]
    dtype: torch.dtype = torch.float32

    def __post_init__(self):
        if not isinstance(self.type, str) or self.type not in ("StorageBuffer", "UniformBuffer"):
            raise ValueError(f"Unsupported buffer type: {self.type!r}")
        object.__setattr__(self, "shape", _validate_shape(self.shape))
        if not isinstance(self.dtype, torch.dtype) or self.dtype not in BRIDGE_DTYPES:
            raise ValueError(
                f"Unsupported buffer dtype: {self.dtype}; buffer inputs require a "
                "bridge-supported dtype"
            )

    def validate(self, tensor: torch.Tensor, symbols: dict[str, int], port: str,
                 device: torch.device = torch.device("cpu")):
        if not isinstance(tensor, torch.Tensor):
            raise TypeError(f"{port}: expected torch.Tensor, received {type(tensor).__name__}")
        if tensor.dtype != self.dtype:
            raise ValueError(f"{port}: expected dtype {self.dtype}, received {tensor.dtype}")
        _validate_tensor_structure(tensor, self.shape, symbols, port, device)
