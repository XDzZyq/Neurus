"""Tensor metadata contracts; symbolic dimensions are shared within an invocation."""

from dataclasses import dataclass

import torch

DTYPES = {
    torch.float16: "float16",
    torch.float32: "float32",
    torch.float64: "float64",
    torch.bfloat16: "bfloat16",
    torch.int32: "int32",
    torch.int64: "int64",
    torch.uint8: "uint8",
    torch.bool: "bool",
}


@dataclass(frozen=True)
class TensorSpec:
    shape: tuple[int | str, ...]
    dtype: torch.dtype = torch.float32

    def __post_init__(self):
        object.__setattr__(self, "shape", tuple(self.shape))
        if self.dtype not in DTYPES:
            raise ValueError(f"Unsupported dtype: {self.dtype}")
        if len(self.shape) > 32:
            raise ValueError("Tensor rank must not exceed 32")
        for dimension in self.shape:
            if type(dimension) is int and dimension >= 0:
                continue
            if isinstance(dimension, str) and dimension.isidentifier():
                continue
            raise ValueError(f"Invalid dimension: {dimension!r}; use a nonnegative integer or symbol")

    def validate(self, tensor: torch.Tensor, symbols: dict[str, int], port: str,
                 device: torch.device = torch.device("cpu")):
        if not isinstance(tensor, torch.Tensor):
            raise TypeError(f"{port}: expected torch.Tensor, received {type(tensor).__name__}")
        if tensor.layout != torch.strided or tensor.is_quantized:
            raise ValueError(f"{port}: expected a dense strided tensor")
        if tensor.device != device:
            raise ValueError(f"{port}: expected device {device}, received {tensor.device}")
        if tensor.dtype != self.dtype:
            raise ValueError(f"{port}: expected dtype {self.dtype}, received {tensor.dtype}")
        if tensor.ndim != len(self.shape):
            raise ValueError(f"{port}: expected shape {self.shape}, received {tuple(tensor.shape)}")
        for axis, (expected, actual) in enumerate(zip(self.shape, tensor.shape)):
            if isinstance(expected, str):
                expected = symbols.setdefault(expected, actual)
            if expected != actual:
                raise ValueError(
                    f"{port}: expected shape {self.shape} with {symbols}, "
                    f"received {tuple(tensor.shape)} (axis {axis})"
                )
