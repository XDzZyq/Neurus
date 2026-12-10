"""Neurus neural render-pass contracts and CPU reference executor."""

from .executor import PassExecutor
from .pass_module import Pass
from .specs import TensorSpec

__all__ = ["Pass", "PassExecutor", "TensorSpec"]
