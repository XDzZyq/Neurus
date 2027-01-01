import json
import sys
from pathlib import Path
from types import ModuleType

import pytest
import torch
from torch import nn

from neurus_bridge import NeurusBridge, select_backend

# The production host provides these native module roots. Standalone pytest
# supplies their package paths without starting a renderer or CPython embed.
_python_root = Path(__file__).resolve().parents[2] / "res" / "python" / "neurus"
_neurus = ModuleType("neurus")
_neurus.__path__ = [str(_python_root)]
_render = ModuleType("neurus.render")
_render.__path__ = [str(_python_root / "render")]
_neurus.render = _render
sys.modules["neurus"] = _neurus
sys.modules["neurus.render"] = _render

from neurus.render.neural import Camera, Pass, PassExecutor, TensorSpec
from neurus.render.neural.specs import IMAGE_FORMATS


class PositionPass(Pass):
    def __init__(self):
        super().__init__()
        self.def_input("pos", shape=("H", "W", 4), dtype=torch.float32, format="rgba16f")
        self.def_output("deep_pos", like="pos")
        self.nn = nn.Sequential(nn.Linear(4, 8), nn.ReLU(), nn.Linear(8, 4))

    def forward(self, pos):
        return self.nn(pos)


class DLPackProducer:
    def __init__(self, tensor):
        self.tensor = tensor

    def __dlpack_device__(self):
        return self.tensor.__dlpack_device__()

    def __dlpack__(self, stream=None):
        return self.tensor.__dlpack__(stream=stream)


def test_module_hooks_parameters_and_model_parity():
    torch.manual_seed(9)
    model = PositionPass().eval()
    events = []
    model.register_forward_pre_hook(lambda *_: events.append("pre"))
    model.register_forward_hook(lambda *_: events.append("post"))
    buffer = NeurusBridge().allocate((2, 4, 4))
    tensor = torch.from_dlpack(buffer)
    tensor.normal_()
    outputs = PassExecutor(model).execute(pos=buffer)
    assert events == ["pre", "post"]
    with torch.inference_mode():
        torch.testing.assert_close(torch.from_dlpack(outputs["deep_pos"]), model(tensor))
    assert "nn.0.weight" in model.state_dict()


def test_invalid_input_is_rejected_before_forward():
    model = PositionPass()
    model.register_forward_pre_hook(lambda *_: pytest.fail("forward should not run"))
    executor = PassExecutor(model)
    with pytest.raises(ValueError, match="input pos.*dtype"):
        executor.execute(pos=torch.zeros(2, 3, 4, dtype=torch.float64))
    with pytest.raises(ValueError, match="input pos.*shape"):
        executor.execute(pos=torch.zeros(2, 3, 5))
    with pytest.raises(ValueError, match="input ports"):
        executor.execute(other=torch.zeros(2, 3, 4))


@pytest.mark.parametrize("result,match", [
    (lambda x: x.double(), "dtype"),
    (lambda x: x[..., :2], "shape"),
    (lambda x: {"wrong": x}, "output ports"),
    (lambda x: {"deep_pos": 7}, "torch.Tensor"),
    (lambda x: (x,), "Return one tensor"),
])
def test_invalid_output_diagnostics(result, match):
    class Broken(PositionPass):
        def forward(self, pos):
            return result(pos)

    with pytest.raises((TypeError, ValueError), match=match):
        PassExecutor(Broken()).execute(pos=torch.zeros(2, 3, 4))


def test_hook_output_is_validated():
    model = PositionPass()
    model.register_forward_hook(lambda _module, _args, output: output.double())
    with pytest.raises(ValueError, match="output deep_pos.*dtype"):
        PassExecutor(model).execute(pos=torch.zeros(1, 1, 4))


def test_symbols_across_inputs_and_outputs():
    class Pair(Pass):
        def __init__(self):
            super().__init__()
            self.def_input("a", shape=("N", "W", 4), dtype=torch.float32, format="rgba16f")
            self.def_input("b", shape=("N", "W", 4), dtype=torch.float32, format="rgba16f")
            self.def_output("sum", like="a")
            self.def_output("difference", like="a")

        def forward(self, a, b):
            return {"sum": a + b, "difference": a - b}

    executor = PassExecutor(Pair())
    with pytest.raises(ValueError, match="input b.*shape"):
        executor.execute(a=torch.zeros(2, 3, 4), b=torch.zeros(4, 3, 4))
    outputs = executor.execute(a=torch.ones(2, 3, 4), b=torch.ones(2, 3, 4))
    torch.testing.assert_close(torch.from_dlpack(outputs["sum"]), torch.full((2, 3, 4), 2.0))


def test_noncontiguous_output_and_retained_generation():
    class Transpose(Pass):
        def __init__(self):
            super().__init__()
            self.def_input("x", shape=("H", "W", 4), dtype=torch.float32, format="rgba16f")
            self.def_output("y", shape=("W", "H", 4), dtype=torch.float32, format="rgba16f")

        def forward(self, x):
            return x.transpose(0, 1)

    executor = PassExecutor(Transpose())
    values = torch.arange(24.0).reshape(2, 3, 4)
    first = torch.from_dlpack(executor.execute(x=values)["y"])
    second = executor.execute(x=torch.zeros(5, 7, 4))
    assert tuple(torch.from_dlpack(second["y"]).shape) == (7, 5, 4)
    torch.testing.assert_close(first, values.transpose(0, 1))


def test_exceptions_propagate_and_subsequent_run_works():
    class Sometimes(Pass):
        def __init__(self):
            super().__init__()
            self.fail = True
            self.def_input("x", shape=("H", "W", 1), format="r32sfloat")
            self.def_output("y", like="x")

        def forward(self, x):
            if self.fail:
                raise RuntimeError("intentional forward failure")
            return x

    model = Sometimes()
    executor = PassExecutor(model)
    with pytest.raises(RuntimeError, match="intentional"):
        executor.execute(x=torch.ones(1, 1, 1))
    model.fail = False
    assert torch.from_dlpack(executor.execute(x=torch.ones(1, 1, 1))["y"]).item() == 1


def test_training_mode_is_not_changed_and_executor_disables_autograd():
    model = PositionPass().train()
    result = PassExecutor(model).execute(pos=torch.ones(2, 3, 4, requires_grad=True))
    assert model.training
    assert not torch.from_dlpack(result["deep_pos"]).requires_grad
    # Outside the executor it remains a normal differentiable nn.Module.
    model(torch.ones(2, 3, 4)).sum().backward()
    assert model.nn[0].weight.grad is not None


@pytest.mark.skipif(not torch.cuda.is_available(), reason="CUDA device unavailable")
def test_execute_into_cuda_buffers_keeps_model_and_output_on_gpu():
    device = torch.device("cuda", 0)
    model = PositionPass().to(device).eval()
    source = torch.randn(2, 4, 4, device=device)
    target = torch.empty_like(source)
    with torch.inference_mode():
        expected = model(source)
    PassExecutor(model).execute_into(
        outputs={"deep_pos": DLPackProducer(target)}, pos=DLPackProducer(source))
    torch.cuda.synchronize(device)
    assert target.device == device
    torch.testing.assert_close(target, expected)

    with pytest.raises(ValueError, match="one device"):
        PassExecutor(model).execute_into(
            outputs={"deep_pos": torch.empty_like(source, device="cpu")}, pos=source)


def test_execute_into_cpu_buffers_and_tensor_contracts():
    torch.manual_seed(10)
    model = PositionPass().eval()
    source = torch.randn(2, 4, 4)
    target = torch.empty_like(source)
    with torch.inference_mode():
        expected = model(source)

    executor = PassExecutor(model)
    assert executor.execute_into(
        outputs={"deep_pos": DLPackProducer(target)},
        pos=DLPackProducer(source)) is None
    torch.testing.assert_close(target, expected)

    # Existing tensors are valid targets too; the caller retains their storage.
    source.fill_(1)
    executor.execute_into(outputs={"deep_pos": target}, pos=source)
    with torch.inference_mode():
        torch.testing.assert_close(target, model(source))

    with pytest.raises(ValueError, match="output ports"):
        executor.execute_into(outputs={}, pos=source)
    with pytest.raises(ValueError, match="one device"):
        executor.execute_into(outputs={"deep_pos": torch.empty_like(target, device="meta")},
                              pos=source)
    with pytest.raises(ValueError, match="Model state"):
        PassExecutor(PositionPass().to("meta")).execute_into(
            outputs={"deep_pos": target}, pos=source)
    with pytest.raises(ValueError, match="input pos.*dtype"):
        executor.execute_into(outputs={"deep_pos": target}, pos=source.double())
    with pytest.raises(ValueError, match="output deep_pos.*shape"):
        executor.execute_into(outputs={"deep_pos": torch.empty(1, 4, 4)}, pos=source)


def test_execute_into_rejects_invalid_forward_result_before_copy():
    class WrongResult(PositionPass):
        def forward(self, pos):
            return pos.double()

    target = torch.full((2, 4, 4), 7.0)
    with pytest.raises(ValueError, match="output deep_pos.*dtype"):
        PassExecutor(WrongResult()).execute_into(
            outputs={"deep_pos": target}, pos=torch.zeros_like(target))
    torch.testing.assert_close(target, torch.full_like(target, 7.0))


def test_meta_device_rejected_without_silent_transfer():
    with pytest.raises(ValueError, match="Model state"):
        PassExecutor(PositionPass().to("meta")).execute(pos=torch.zeros(1, 1, 4))
    with pytest.raises(ValueError, match="expected device cpu"):
        PassExecutor(PositionPass()).execute(pos=torch.empty(1, 1, 4, device="meta"))


def test_declarations_are_validated_and_externally_readonly():
    model = PositionPass()
    with pytest.raises(ValueError, match="Duplicate"):
        model.def_input("pos", shape=("H", "W", 4), format="rgba16f")
    with pytest.raises(ValueError, match="Unknown input"):
        model.def_output("other", like="missing")
    with pytest.raises(ValueError, match="cannot be combined"):
        model.def_output("other", like="pos", shape=(1,))
    with pytest.raises(TypeError):
        model.input_specs["other"] = TensorSpec(("H", "W", 4), torch.float16)
    with pytest.raises(ValueError, match="dimension"):
        TensorSpec((-1,))


def test_camera_buffers_validation_and_device_transfer():
    view_proj = torch.eye(4, dtype=torch.float32)
    view = torch.arange(16, dtype=torch.float32).reshape(4, 4)
    camera = Camera(view_proj, view)
    assert set(dict(camera.named_buffers())) == {"view_proj", "view"}
    assert list(camera.parameters()) == []
    assert tuple(camera.view_proj.shape) == (4, 4)
    assert camera.view.dtype == torch.float32
    assert camera.view_proj.device.type == "cpu"
    torch.testing.assert_close(camera.view_proj, view_proj)
    torch.testing.assert_close(camera.view, view)

    moved = camera.to("meta")
    assert moved.view_proj.device.type == "meta"
    assert moved.view.device.type == "meta"

    with pytest.raises(TypeError, match="torch.Tensor"):
        Camera(torch.eye(4).tolist(), torch.eye(4))
    with pytest.raises(ValueError, match="shape"):
        Camera(torch.eye(3), torch.eye(4))
    with pytest.raises(ValueError, match="dtype"):
        Camera(torch.eye(4, dtype=torch.float64), torch.eye(4))
    with pytest.raises(ValueError, match="device"):
        Camera(torch.eye(4), torch.eye(4, device="meta"))


def test_def_camera_declaration_validation():
    model = Pass()
    assert model.camera_inputs == frozenset()
    model.def_camera("camera")
    assert model.camera_inputs == frozenset({"camera"})
    with pytest.raises(AttributeError):
        model.camera_inputs.add("camera")
    with pytest.raises(ValueError, match="Duplicate"):
        model.def_camera("camera")
    model.def_camera("shadow")
    assert model.camera_inputs == frozenset({"camera", "shadow"})

    with pytest.raises(ValueError, match="Invalid port name"):
        Pass().def_camera("not valid")

    conflict = Pass()
    conflict.def_input("camera", shape=("H", "W", 4), format="rgba16f")
    with pytest.raises(ValueError, match="conflict"):
        conflict.def_camera()

    reverse = Pass()
    reverse.def_camera()
    with pytest.raises(ValueError, match="conflict"):
        reverse.def_input("camera", shape=("H", "W", 4), format="rgba16f")
    reverse.def_output("camera", shape=("H", "W", 4), format="rgba16f")


class CameraPass(Pass):
    def __init__(self):
        super().__init__()
        self.def_input("image", shape=("H", "W", 4), dtype=torch.float16)
        self.def_output("outputImage", like="image")
        self.def_camera()
        self.seen_camera = None

    def forward(self, image, camera):
        self.seen_camera = camera
        return (image.float() * camera.view_proj[0, 1] + camera.view[1, 0]).half()


def test_executor_camera_contract():
    model = CameraPass()
    executor = PassExecutor(model)
    image = torch.ones(2, 3, 4, dtype=torch.float16)
    view_proj = torch.eye(4)
    view_proj[0, 1] = 2.0
    view = torch.eye(4)
    view[1, 0] = 3.0
    camera = Camera(view_proj, view)
    expected = (image.float() * 2.0 + 3.0).half()

    with pytest.raises(ValueError, match="missing camera input"):
        executor.execute(image=image)
    with pytest.raises(ValueError, match="not declared"):
        PassExecutor(PositionPass()).execute(pos=torch.zeros(2, 3, 4), camera=camera)
    with pytest.raises(TypeError, match="Camera"):
        executor.execute(image=image, camera=view_proj)

    bad_shape = Camera(torch.eye(4), torch.eye(4))
    bad_shape.view_proj = torch.eye(3)
    with pytest.raises(ValueError, match="shape"):
        executor.execute(image=image, camera=bad_shape)
    bad_dtype = Camera(torch.eye(4), torch.eye(4))
    bad_dtype.view = torch.eye(4, dtype=torch.float64)
    with pytest.raises(ValueError, match="dtype"):
        executor.execute(image=image, camera=bad_dtype)
    bad_device = Camera(torch.eye(4, device="meta"), torch.eye(4, device="meta"))
    with pytest.raises(ValueError, match="device"):
        executor.execute(image=image, camera=bad_device)

    outputs = executor.execute(image=image, camera=camera)
    assert model.seen_camera is camera
    torch.testing.assert_close(torch.from_dlpack(outputs["outputImage"]), expected)

    target = torch.empty_like(image)
    executor.execute_into(
        outputs={"outputImage": target}, image=image, camera=camera)
    assert model.seen_camera is camera
    torch.testing.assert_close(target, expected)
    with pytest.raises(ValueError, match="missing camera input"):
        executor.execute_into(outputs={"outputImage": target}, image=image)
    with pytest.raises(ValueError, match="not declared"):
        PassExecutor(PositionPass()).execute_into(
            outputs={"deep_pos": torch.empty(2, 3, 4)},
            pos=torch.zeros(2, 3, 4),
            camera=camera,
        )


def test_declares_dynamic_ports_and_format_defaults():
    class Declarations(Pass):
        def __init__(self):
            super().__init__()
            self.def_input("first", shape=("H", "W", 4), dtype=torch.float32, format="rgba8srgb")
            self.def_camera("main")
            self.def_buffer_input("lights", shape=("N", 12), dtype=torch.float32)
            self.def_input("second", shape=("H", "W", 1), dtype=torch.uint32)
            self.def_output("copy", like="first")
            self.def_output("count", shape=("H", "W", 1), format="r32uint")

    model = Declarations()
    assert list(model.input_specs) == ["first", "second"]
    assert list(model.buffer_inputs) == ["lights"]
    assert list(model.output_specs) == ["copy", "count"]
    manifest = model.describe_ports()
    assert [entry["name"] for entry in manifest["inputs"]] == ["first", "main", "lights", "second"]
    assert [entry["kind"] for entry in manifest["inputs"]] == ["image", "camera", "buffer", "image"]
    assert [entry["name"] for entry in manifest["outputs"]] == ["copy", "count"]
    first = model.input_specs["first"]
    assert (first.format, first.dtype, first.storage_dtype, first.channels, first.usage) == (
        "rgba8srgb", torch.float32, torch.uint8, 4, "color_sampled")
    copied = model.output_specs["copy"]
    assert (copied.format, copied.dtype, copied.storage_dtype, copied.usage) == (
        "rgba8srgb", torch.float32, torch.uint8, "color_sampled")
    second = model.input_specs["second"]
    assert (second.format, second.dtype, second.storage_dtype, second.channels, second.usage) == (
        "r32uint", torch.uint32, torch.uint32, 1, "storage_sampled")
    assert manifest["inputs"][0] == {
        "kind": "image", "name": "first", "type": "sampler2D",
        "model_dtype": "float32", "storage_dtype": "uint8",
        "shape": ["H", "W", 4], "format": "rgba8srgb", "usage": "color_sampled",
    }
    assert manifest["inputs"][1] == {"kind": "camera", "name": "main", "type": "CameraUBO"}
    assert manifest["inputs"][2] == {
        "kind": "buffer", "name": "lights", "type": "StorageBuffer",
        "dtype": "float32", "shape": ["N", 12],
    }
    assert manifest["outputs"][1] == {
        "kind": "image", "name": "count", "type": "image2D",
        "model_dtype": "uint32", "storage_dtype": "uint32",
        "shape": ["H", "W", 1], "format": "r32uint", "usage": "storage_sampled",
    }

    expected_formats = {
        "rgba16f": ("sampler2D", torch.float16, "float16", 4, "storage_sampled"),
        "rgba8unorm": ("sampler2D", torch.uint8, "uint8", 4, "storage_sampled"),
        "rgba8srgb": ("sampler2D", torch.uint8, "uint8", 4, "color_sampled"),
        "r8unorm": ("sampler2D", torch.uint8, "uint8", 1, "storage_sampled"),
        "r32uint": ("usampler2D", torch.uint32, "uint32", 1, "storage_sampled"),
        "r32sfloat": ("sampler2D", torch.float32, "float32", 1, "storage_sampled"),
        "d32sfloat": ("sampler2D", torch.float32, "float32", 1, "depth_sampled"),
    }
    assert set(IMAGE_FORMATS) == set(expected_formats)
    formats = Pass()
    for format_name, (input_type, storage_dtype, _, channels, _) in expected_formats.items():
        formats.def_input(format_name, shape=("H", "W", channels), format=format_name)
        spec = formats.input_specs[format_name]
        assert spec.dtype == storage_dtype
        assert spec.storage_dtype == storage_dtype
        assert spec.channels == channels
        assert spec.format == format_name
        assert spec.format_spec.input_type == input_type
        assert spec.usage == expected_formats[format_name][4]
    entries = {entry["name"]: entry for entry in formats.describe_ports()["inputs"]}
    for format_name, (input_type, _, dtype_name, channels, usage) in expected_formats.items():
        entry = entries[format_name]
        assert entry == {
            "kind": "image", "name": format_name, "type": input_type,
            "model_dtype": dtype_name, "storage_dtype": dtype_name,
            "shape": ["H", "W", channels], "format": format_name, "usage": usage,
        }

    inferred = Pass()
    inferred.def_input("f16_rgba", shape=("H", "W", 4), dtype=torch.float16)
    inferred.def_input("u8_rgba", shape=("H", "W", 4), dtype=torch.uint8)
    inferred.def_input("u8_r", shape=("H", "W", 1), dtype=torch.uint8)
    inferred.def_input("u32_r", shape=("H", "W", 1), dtype=torch.uint32)
    inferred.def_input("f32_r", shape=("H", "W", 1), dtype=torch.float32)
    assert {name: spec.format for name, spec in inferred.input_specs.items()} == {
        "f16_rgba": "rgba16f",
        "u8_rgba": "rgba8unorm",
        "u8_r": "r8unorm",
        "u32_r": "r32uint",
        "f32_r": "r32sfloat",
    }

    explicit = Pass()
    explicit.def_input("color", shape=("H", "W", 4), dtype=torch.float32,
                       format="rgba8unorm", usage="color_sampled")
    explicit.def_output("copied", like="color")
    out = explicit.output_specs["copied"]
    assert explicit.input_specs["color"].usage == "color_sampled"
    assert (out.format, out.dtype, out.storage_dtype, out.usage) == (
        "rgba8unorm", torch.float32, torch.uint8, "color_sampled")

    elevated = Pass()
    elevated.def_input("positions", shape=("H", "W", 4), dtype=torch.int16, format="rgba16f")
    elevated.def_input("complex", shape=("H", "W", 4), dtype=torch.complex64, format="rgba16f")
    elevated.def_output("projected", shape=("H", "W", 4), dtype=torch.float64, format="rgba16f")
    assert elevated.input_specs["positions"].dtype == torch.int16
    assert elevated.input_specs["positions"].storage_dtype == torch.float16
    assert elevated.input_specs["complex"].dtype == torch.complex64
    elevated_manifest = elevated.describe_ports()
    elevated_inputs = {entry["name"]: entry for entry in elevated_manifest["inputs"]}
    assert elevated_inputs["positions"]["model_dtype"] == "int16"
    assert elevated_inputs["positions"]["storage_dtype"] == "float16"
    assert elevated_inputs["complex"]["model_dtype"] == "complex64"
    assert elevated_manifest["outputs"][0]["model_dtype"] == "float64"
    assert elevated_manifest["outputs"][0]["storage_dtype"] == "float16"


def test_execute_rejects_bridge_unsupported_output_dtype():
    class Int16Output(Pass):
        def __init__(self):
            super().__init__()
            self.def_input("x", shape=("H", "W", 1), dtype=torch.float32, format="r32sfloat")
            self.def_output("y", shape=("H", "W", 1), dtype=torch.int16, format="r32sfloat")

        def forward(self, x):
            return x.to(torch.int16)

    with pytest.raises(ValueError, match="execute_into"):
        PassExecutor(Int16Output()).execute(x=torch.ones(1, 1, 1))


def test_execute_allocates_r32uint_output_through_bridge():
    class CountPass(Pass):
        def __init__(self):
            super().__init__()
            self.def_input("x", shape=("H", "W", 1), dtype=torch.uint32, format="r32uint")
            self.def_output("y", shape=("H", "W", 1), dtype=torch.uint32, format="r32uint")

        def forward(self, x):
            return x

    values = torch.tensor([[[1], [2]], [[3], [4]]], dtype=torch.uint32)
    outputs = PassExecutor(CountPass()).execute(x=values)
    result = torch.from_dlpack(outputs["y"])
    assert result.dtype == torch.uint32
    assert torch.equal(result, values)


def test_buffer_dtype_requires_bridge_support():
    unsupported = [torch.int8, torch.complex64]
    if isinstance(getattr(torch, "uint16", None), torch.dtype):
        unsupported.append(torch.uint16)
    for dtype in unsupported:
        with pytest.raises(ValueError, match="buffer dtype"):
            Pass().def_buffer_input("b", shape=("N", 4), dtype=dtype)

    model = Pass()
    model.def_input("quantized", shape=("H", "W", 4), dtype=torch.int8, format="rgba16f")
    model.def_input("complex", shape=("H", "W", 4), dtype=torch.complex64, format="rgba16f")
    model.def_buffer_input("counts", shape=("N", 4), dtype=torch.uint32)
    assert model.input_specs["quantized"].dtype == torch.int8
    assert model.input_specs["complex"].dtype == torch.complex64
    assert model.buffer_inputs["counts"].dtype == torch.uint32


def test_declaration_rejects_invalid_combinations():
    with pytest.raises(ValueError, match="format"):
        Pass().def_input("x", shape=("H", "W", 4), format="rgba32f")
    with pytest.raises(ValueError, match="format"):
        Pass().def_input("x", shape=("H", "W", 4), dtype=torch.float32)
    with pytest.raises(ValueError, match="format"):
        Pass().def_input("x", shape=("H", "W", 2), dtype=torch.float16)
    with pytest.raises(ValueError, match="format"):
        Pass().def_input("x", shape=("H", "W", "C"), dtype=torch.float16)
    with pytest.raises(ValueError, match="dtype"):
        Pass().def_input("x", shape=("H", "W", 4), format="rgba16f", dtype="float32")
    with pytest.raises(ValueError, match="dtype"):
        Pass().def_input("x", shape=("H", "W", 4), format="rgba16f", dtype=torch.qint8)
    with pytest.raises(ValueError, match="channel"):
        Pass().def_input("x", shape=("H", "W", 3), format="rgba16f")
    with pytest.raises(ValueError, match="channel"):
        Pass().def_input("x", shape=("H", "W", 4), format="r8unorm")
    with pytest.raises(ValueError, match="channel"):
        Pass().def_input("x", shape=("H", "W", "C"), format="rgba16f")
    with pytest.raises(ValueError, match="shape"):
        Pass().def_input("x", shape=("H", "W"), format="rgba16f")
    with pytest.raises(ValueError, match="usage"):
        Pass().def_input("x", shape=("H", "W", 4), format="rgba16f", usage="depth_sampled")
    with pytest.raises(ValueError, match="usage"):
        Pass().def_input("x", shape=("H", "W", 4), format="rgba16f", usage="logical")
    with pytest.raises(ValueError, match="usage"):
        Pass().def_input("x", shape=("H", "W", 1), format="d32sfloat", usage="storage_sampled")
    with pytest.raises(ValueError, match="usage"):
        Pass().def_input("x", shape=("H", "W", 4), format="rgba16f", usage=7)

    duplicate = Pass()
    duplicate.def_input("image", shape=("H", "W", 4), format="rgba16f")
    with pytest.raises(ValueError, match="Duplicate"):
        duplicate.def_input("image", shape=("H", "W", 4), format="rgba16f")
    with pytest.raises(ValueError, match="Duplicate"):
        duplicate.def_camera("image")
    with pytest.raises(ValueError, match="Duplicate"):
        duplicate.def_buffer_input("image", shape=("N", 4), dtype=torch.float32)
    duplicate.def_camera("camera")
    with pytest.raises(ValueError, match="Duplicate"):
        duplicate.def_input("camera", shape=("H", "W", 4), format="rgba16f")
    with pytest.raises(ValueError, match="Duplicate"):
        duplicate.def_buffer_input("camera", shape=("N", 4), dtype=torch.float32)
    duplicate.def_buffer_input("lights", shape=("N", 4), dtype=torch.float32)
    with pytest.raises(ValueError, match="Duplicate"):
        duplicate.def_camera("lights")
    with pytest.raises(ValueError, match="Duplicate"):
        duplicate.def_input("lights", shape=("H", "W", 4), format="rgba16f")
    duplicate.def_output("out", shape=("H", "W", 4), format="rgba16f")
    with pytest.raises(ValueError, match="Duplicate"):
        duplicate.def_output("out", shape=("H", "W", 4), format="rgba16f")

    like_source = Pass()
    like_source.def_input("source", shape=("H", "W", 4), format="rgba16f")
    for kwargs in (
        {"shape": ("H", "W", 4)},
        {"dtype": torch.float16},
        {"format": "rgba16f"},
        {"usage": "storage_sampled"},
    ):
        with pytest.raises(ValueError, match="cannot be combined"):
            like_source.def_output("out", like="source", **kwargs)
    with pytest.raises(ValueError, match="shape"):
        like_source.def_output("out")

    for declare in (
        lambda: Pass().def_input("bad-name", shape=("H", "W", 4), format="rgba16f"),
        lambda: Pass().def_output("bad-name", shape=("H", "W", 4), format="rgba16f"),
        lambda: Pass().def_camera("class"),
        lambda: Pass().def_camera("1camera"),
        lambda: Pass().def_buffer_input("two words", shape=("N", 4), dtype=torch.float32),
        lambda: Pass().def_buffer_input(7, shape=("N", 4), dtype=torch.float32),
    ):
        with pytest.raises(ValueError, match="Invalid port name"):
            declare()

    for reserved in ("outputs", "output_storage_dtypes"):
        for declare in (
            lambda name=reserved: Pass().def_input(
                name, shape=("H", "W", 4), format="rgba16f"),
            lambda name=reserved: Pass().def_output(
                name, shape=("H", "W", 4), format="rgba16f"),
            lambda name=reserved: Pass().def_camera(name),
            lambda name=reserved: Pass().def_buffer_input(
                name, shape=("N", 4), dtype=torch.float32),
        ):
            with pytest.raises(ValueError, match="reserved"):
                declare()

    with pytest.raises(ValueError, match="type"):
        Pass().def_buffer_input("b", type="CameraUBO", shape=("N", 4), dtype=torch.float32)
    with pytest.raises(ValueError, match="dimension"):
        Pass().def_buffer_input("b", shape=(-1, 4), dtype=torch.float32)
    with pytest.raises(ValueError, match="dtype"):
        Pass().def_buffer_input("b", shape=("N", 4), dtype="float32")


def test_executor_named_cameras_and_buffers():
    class NamedInputs(Pass):
        def __init__(self):
            super().__init__()
            self.def_input("image", shape=("H", "W", 4), dtype=torch.float16)
            self.def_camera("primary")
            self.def_camera("secondary")
            self.def_buffer_input("weights", shape=("N", 4), dtype=torch.float32)
            self.def_output("out", like="image")
            self.seen = None

        def forward(self, image, primary, secondary, weights):
            self.seen = (image, primary, secondary, weights)
            factor = (
                primary.view_proj[0, 1]
                + secondary.view[1, 0]
                + weights[0, 0]
            )
            return (image.float() * factor).half()

    model = NamedInputs()
    executor = PassExecutor(model)
    image = torch.ones(2, 3, 4, dtype=torch.float16)
    primary_proj = torch.eye(4)
    primary_proj[0, 1] = 2.0
    secondary_view = torch.eye(4)
    secondary_view[1, 0] = 3.0
    primary = Camera(primary_proj, torch.eye(4))
    secondary = Camera(torch.eye(4), secondary_view)
    weights = torch.arange(20.0).reshape(5, 4)
    weights[0, 0] = 1.0
    expected = (image.float() * 6.0).half()

    outputs = executor.execute(
        image=image, primary=primary, secondary=secondary, weights=weights)
    _, primary_seen, secondary_seen, weights_seen = model.seen
    assert primary_seen is primary
    assert secondary_seen is secondary
    assert weights_seen is weights
    torch.testing.assert_close(torch.from_dlpack(outputs["out"]), expected)

    target = torch.zeros_like(image)
    executor.execute_into(
        outputs={"out": target},
        image=image,
        primary=primary,
        secondary=secondary,
        weights=weights,
    )
    torch.testing.assert_close(target, expected)

    with pytest.raises(ValueError, match="missing camera input"):
        executor.execute(image=image, secondary=secondary, weights=weights)
    with pytest.raises(TypeError, match="Camera"):
        executor.execute(
            image=image, primary=torch.eye(4), secondary=secondary, weights=weights)
    bad_dtype = Camera(torch.eye(4), torch.eye(4))
    bad_dtype.view_proj = torch.eye(4, dtype=torch.float64)
    with pytest.raises(ValueError, match="dtype"):
        executor.execute(
            image=image, primary=bad_dtype, secondary=secondary, weights=weights)
    bad_device = Camera(torch.eye(4, device="meta"), torch.eye(4, device="meta"))
    with pytest.raises(ValueError, match="device"):
        executor.execute(
            image=image, primary=bad_device, secondary=secondary, weights=weights)
    with pytest.raises(ValueError, match="input weights.*shape"):
        executor.execute(
            image=image,
            primary=primary,
            secondary=secondary,
            weights=torch.zeros(5, 3, dtype=torch.float32),
        )
    with pytest.raises(ValueError, match="input weights.*dtype"):
        executor.execute(
            image=image,
            primary=primary,
            secondary=secondary,
            weights=torch.zeros(5, 4, dtype=torch.float16),
        )


def test_execute_into_casts_only_when_output_storage_differs(monkeypatch):
    class FloatOutput(Pass):
        def __init__(self):
            super().__init__()
            self.def_input("x", shape=("H", "W", 4), dtype=torch.float32, format="rgba16f")
            self.def_output("y", shape=("H", "W", 4), dtype=torch.float32, format="rgba16f")

        def forward(self, x):
            return x * 1.5

    model = FloatOutput()
    executor = PassExecutor(model)
    x = torch.randn(2, 3, 4, dtype=torch.float32)
    expected = x * 1.5
    calls = []
    original_to = torch.Tensor.to

    def counting_to(tensor, *args, **kwargs):
        calls.append(args[0] if args else kwargs.get("dtype"))
        return original_to(tensor, *args, **kwargs)

    target16 = torch.zeros_like(x, dtype=torch.float16)
    with monkeypatch.context() as patch:
        patch.setattr(torch.Tensor, "to", counting_to)
        executor.execute_into(
            outputs={"y": target16},
            output_storage_dtypes={"y": torch.float16},
            x=x,
        )
    assert len(calls) == 1
    torch.testing.assert_close(target16, expected.half())

    target32 = torch.zeros_like(x)
    calls.clear()
    with monkeypatch.context() as patch:
        patch.setattr(torch.Tensor, "to", counting_to)
        executor.execute_into(
            outputs={"y": target32},
            output_storage_dtypes={"y": torch.float32},
            x=x,
        )
    assert calls == []
    assert torch.equal(target32, expected)

    named16 = torch.zeros_like(x, dtype=torch.float16)
    executor.execute_into(
        outputs={"y": named16},
        output_storage_dtypes={"y": "float16"},
        x=x,
    )
    torch.testing.assert_close(named16, expected.half())

    direct = torch.zeros_like(x)
    executor.execute_into(outputs={"y": direct}, x=x)
    assert torch.equal(direct, expected)

    with pytest.raises(ValueError, match="output y.*dtype"):
        executor.execute_into(
            outputs={"y": torch.zeros_like(x, dtype=torch.float16)},
            x=x,
        )
    with pytest.raises(ValueError, match="storage dtype"):
        executor.execute_into(
            outputs={"y": torch.zeros_like(x, dtype=torch.float16)},
            output_storage_dtypes={"y": torch.float32},
            x=x,
        )
    with pytest.raises(ValueError, match="storage dtype"):
        executor.execute_into(
            outputs={"y": torch.zeros_like(x)},
            output_storage_dtypes={"y": torch.float16},
            x=x,
        )
    with pytest.raises(ValueError, match="storage dtype"):
        executor.execute_into(
            outputs={"y": torch.zeros_like(x)},
            output_storage_dtypes={"other": torch.float32},
            x=x,
        )
    with pytest.raises(ValueError, match="storage dtype"):
        executor.execute_into(
            outputs={"y": torch.zeros_like(x)},
            output_storage_dtypes={"y": "not_a_dtype"},
            x=x,
        )
    with pytest.raises(ValueError, match="output y.*shape"):
        executor.execute_into(
            outputs={"y": torch.zeros(1, 3, 4, dtype=torch.float16)},
            output_storage_dtypes={"y": torch.float16},
            x=x,
        )

    class WrongForward(FloatOutput):
        def forward(self, x):
            return x.half()

    with pytest.raises(ValueError, match="output y.*dtype"):
        PassExecutor(WrongForward()).execute_into(
            outputs={"y": torch.zeros_like(x, dtype=torch.float16)},
            output_storage_dtypes={"y": torch.float16},
            x=x,
        )


def test_symbols_share_across_ports_and_cameras():
    class SymbolPass(Pass):
        def __init__(self):
            super().__init__()
            self.def_input("a", shape=("H", "W", 4), dtype=torch.float32, format="rgba16f")
            self.def_input("b", shape=("H", "W", 4), dtype=torch.float32, format="rgba16f")
            self.def_camera("camera")
            self.def_buffer_input("weights", shape=("N", 4), dtype=torch.float32)
            self.def_buffer_input("bias", shape=("N", 4), dtype=torch.float32)
            self.def_output("transposed", shape=("W", "H", 4), dtype=torch.float32, format="rgba16f")
            self.def_output("scaled", like="a")

        def forward(self, a, b, camera, weights, bias):
            factor = camera.view_proj[0, 1] + 1.0
            total = a + b + (weights.sum() + bias.sum()) * factor
            return {"transposed": total.transpose(0, 1), "scaled": total}

    model = SymbolPass()
    executor = PassExecutor(model)
    camera = Camera(torch.eye(4), torch.eye(4))
    a = torch.arange(24.0).reshape(2, 3, 4)
    b = torch.ones(2, 3, 4)
    weights = torch.ones(5, 4)
    bias = torch.ones(5, 4)
    expected = a + b + weights.sum() + bias.sum()
    outputs = executor.execute(a=a, b=b, camera=camera, weights=weights, bias=bias)
    torch.testing.assert_close(torch.from_dlpack(outputs["transposed"]), expected.transpose(0, 1))
    torch.testing.assert_close(torch.from_dlpack(outputs["scaled"]), expected)

    symbols = {}
    model.buffer_inputs["weights"].validate(torch.zeros(5, 4), symbols, "input weights")
    assert symbols == {"N": 5}
    model.input_specs["a"].validate(torch.zeros(2, 3, 4), symbols, "input a")
    assert symbols == {"N": 5, "H": 2, "W": 3}

    with pytest.raises(ValueError, match="input b.*shape"):
        executor.execute(
            a=a, b=torch.ones(2, 4, 4), camera=camera, weights=weights, bias=bias)
    with pytest.raises(ValueError, match="input bias.*shape"):
        executor.execute(
            a=a, b=b, camera=camera, weights=weights, bias=torch.ones(4, 4))

    target_transposed = torch.zeros(3, 2, 4)
    target_scaled = torch.zeros(2, 3, 4)
    executor.execute_into(
        outputs={"transposed": target_transposed, "scaled": target_scaled},
        a=a,
        b=b,
        camera=camera,
        weights=weights,
        bias=bias,
    )
    torch.testing.assert_close(target_transposed, expected.transpose(0, 1))
    torch.testing.assert_close(target_scaled, expected)


from neurus.render.neural import runtime as neural_runtime


def _port_layout(inputs, outputs):
    return json.dumps({"inputs": inputs, "outputs": outputs})


_SCALE_SOURCE = """
import torch
from neurus.render.neural import Pass

class NeuralPass(Pass):
    def __init__(self):
        super().__init__()
        self.def_input("image", shape=("H", "W", 4), dtype=torch.float16)
        self.def_output("outputImage", like="image")

    def forward(self, image):
        return image * 2
"""

_SCALE_LAYOUT = _port_layout(
    [{"name": "image", "kind": "image", "model_dtype": "float16"}],
    [{"name": "outputImage", "model_dtype": "float16", "storage_dtype": "float16"}],
)


def _cpu_external(tensor, width, height):
    return select_backend("cpu", bytes(16)).import_external_memory(
        tensor.data_ptr(), tensor.numel() * 2,
        (height, width, 4), "float16", "host"
    )


def _run_cpu_external(source, layout, width=2, height=3, camera_producer=None,
                      as_capsules=False):
    source_tensor = torch.randn(height, width, 4, dtype=torch.float16)
    output_tensor = torch.zeros_like(source_tensor)
    input_producer = _cpu_external(source_tensor, width, height)
    output_producer = _cpu_external(output_tensor, width, height)
    if as_capsules:
        input_producer = input_producer.__dlpack__()
        output_producer = output_producer.__dlpack__()
    producers = [input_producer]
    if camera_producer is not None:
        producers.append(camera_producer)
    producers.append(output_producer)
    result = neural_runtime.run(source, "cpu", "0", layout, *producers)
    assert result == ""
    return source_tensor, output_tensor


def test_runtime_cpu_external_execution_and_model_cache():
    assert neural_runtime.cuda_device_count().isdigit()
    source, output = _run_cpu_external(_SCALE_SOURCE, _SCALE_LAYOUT)
    torch.testing.assert_close(output, source * 2)
    source2, output2 = _run_cpu_external(
        _SCALE_SOURCE, _SCALE_LAYOUT, width=1, height=2)
    torch.testing.assert_close(output2, source2 * 2)

    other_source = _SCALE_SOURCE.replace("image * 2", "image * 3")
    source3, output3 = _run_cpu_external(other_source, _SCALE_LAYOUT)
    torch.testing.assert_close(output3, source3 * 3)

    capsule_source, capsule_output = _run_cpu_external(
        _SCALE_SOURCE, _SCALE_LAYOUT, as_capsules=True)
    torch.testing.assert_close(capsule_output, capsule_source * 2)


_CAMERA_SOURCE = """
import torch
from neurus.render.neural import Pass

class NeuralPass(Pass):
    def __init__(self):
        super().__init__()
        self.def_input("image", shape=("H", "W", 4), dtype=torch.float16)
        self.def_output("outputImage", like="image")
        self.def_camera()

    def forward(self, image, camera):
        factor = (
            camera.view_proj[0, 1] * 2.0
            + camera.view_proj[1, 0] * 1.0
            + camera.view[0, 1] * 4.0
            + camera.view[1, 0] * 8.0
        )
        return (image.float() * factor).to(torch.float16)
"""

_CAMERA_LAYOUT = _port_layout(
    [
        {"name": "image", "kind": "image", "model_dtype": "float16"},
        {"name": "camera", "kind": "camera", "model_dtype": "float32"},
    ],
    [{"name": "outputImage", "model_dtype": "float16", "storage_dtype": "float16"}],
)


def _camera_producer(view_proj, view):
    buffer = NeurusBridge().allocate((2, 4, 4), "float32")
    data = torch.from_dlpack(buffer)
    data[0].copy_(view_proj.t())
    data[1].copy_(view.t())
    return buffer


def test_runtime_camera_dlpack_preserves_row_major_matrices():
    view_proj = torch.tensor([
        [1.0, 2.0, 0.0, 0.0],
        [3.0, 1.0, 0.0, 0.0],
        [0.0, 0.0, 1.0, 0.0],
        [0.0, 0.0, 0.0, 1.0],
    ])
    view = torch.tensor([
        [1.0, 5.0, 0.0, 0.0],
        [7.0, 1.0, 0.0, 0.0],
        [0.0, 0.0, 1.0, 0.0],
        [0.0, 0.0, 0.0, 1.0],
    ])
    camera = _camera_producer(view_proj, view)
    source, output = _run_cpu_external(
        _CAMERA_SOURCE, _CAMERA_LAYOUT,
        camera_producer=camera.__dlpack__(),
    )
    # If transpose were skipped, swapped upper/lower entries would give:
    # 3*2 + 2*1 + 7*4 + 5*8 = 76 instead of 83.
    expected_factor = 2.0 * 2.0 + 3.0 * 1.0 + 5.0 * 4.0 + 7.0 * 8.0
    assert expected_factor == 83.0
    torch.testing.assert_close(output, (source.float() * expected_factor).half())


def test_runtime_camera_argument_validation():
    source = torch.randn(1, 1, 4, dtype=torch.float16)
    output = torch.zeros_like(source)
    input_producer = _cpu_external(source, 1, 1)
    output_producer = _cpu_external(output, 1, 1)
    camera = _camera_producer(torch.eye(4), torch.eye(4))
    bad_shape = NeurusBridge().allocate((4, 4), "float32")
    bad_dtype = NeurusBridge().allocate((2, 4, 4), "float16")
    with pytest.raises(ValueError, match="camera: expected shape"):
        neural_runtime.run(
            _SCALE_SOURCE, "cpu", "0", _CAMERA_LAYOUT,
            input_producer, bad_shape, output_producer)
    with pytest.raises(ValueError, match="camera: expected dtype"):
        neural_runtime.run(
            _SCALE_SOURCE, "cpu", "0", _CAMERA_LAYOUT,
            input_producer, bad_dtype, output_producer)
    with pytest.raises(ValueError, match="not declared"):
        neural_runtime.run(
            _SCALE_SOURCE, "cpu", "0", _CAMERA_LAYOUT,
            input_producer, camera, output_producer)
    with pytest.raises(ValueError, match="missing camera input"):
        neural_runtime.run(
            _CAMERA_SOURCE, "cpu", "0", _SCALE_LAYOUT,
            input_producer, output_producer)


def test_runtime_argument_validation():
    assert neural_runtime.cuda_device_count().isdigit()

    source = torch.randn(1, 1, 4, dtype=torch.float16)
    output = torch.zeros_like(source)
    input_producer = _cpu_external(source, 1, 1)
    output_producer = _cpu_external(output, 1, 1)
    base = [_SCALE_SOURCE, "cpu", "0", _SCALE_LAYOUT, input_producer, output_producer]
    mutation_cases = [
        (0, "", "source"),
        (1, "metal", "backend"),
        (2, "-2", "device_index"),
        (2, "bogus", "device_index"),
        (3, "", "port_layout"),
        (3, "not json", "port_layout"),
        (3, json.dumps({}), "port_layout"),
    ]
    for index, value, match in mutation_cases:
        args = list(base)
        args[index] = value
        with pytest.raises(ValueError, match=match):
            neural_runtime.run(*args)


def test_runtime_rejects_tensor_contract_mismatches():
    output = torch.zeros(2, 2, 4, dtype=torch.float16)
    output_producer = _cpu_external(output, 2, 2)
    bad_input = DLPackProducer(torch.zeros(2, 2, 1, dtype=torch.float16))
    with pytest.raises(ValueError, match="input image: expected shape"):
        neural_runtime.run(
            _SCALE_SOURCE, "cpu", "0", _SCALE_LAYOUT,
            bad_input, output_producer)
    float_output = DLPackProducer(torch.zeros(1, 1, 4, dtype=torch.float32))
    with pytest.raises(ValueError, match="outputImage: expected dtype"):
        neural_runtime.run(
            _SCALE_SOURCE, "cpu", "0", _SCALE_LAYOUT,
            _cpu_external(torch.zeros(1, 1, 4, dtype=torch.float16), 1, 1),
            float_output)


def test_runtime_propagates_forward_errors_and_recovers():
    failing = _SCALE_SOURCE.replace("return image * 2", "raise RuntimeError('boom')")
    with pytest.raises(RuntimeError, match="boom"):
        _run_cpu_external(failing, _SCALE_LAYOUT)
    source, output = _run_cpu_external(_SCALE_SOURCE, _SCALE_LAYOUT)
    torch.testing.assert_close(output, source * 2)


_DESCRIBE_SOURCE = """
import torch
from neurus.render.neural import Pass

class NeuralPass(Pass):
    def __init__(self):
        super().__init__()
        self.def_input("color", shape=("H", "W", 4), dtype=torch.float32, format="rgba8srgb")
        self.def_camera("primary")
        self.def_buffer_input("lights", type="UniformBuffer", shape=("N", 12), dtype=torch.float32)
        self.def_output("out", like="color")

    def forward(self, color, primary, lights):
        raise AssertionError("forward must not run during describe")
"""


def test_describe_instantiates_without_forward():
    cache_before = neural_runtime._EXECUTOR
    key_before = neural_runtime._EXECUTOR_KEY
    manifest = neural_runtime.describe(_DESCRIBE_SOURCE)
    assert isinstance(manifest, str)
    assert json.loads(manifest) == {
        "inputs": [
            {
                "kind": "image", "name": "color", "type": "sampler2D",
                "model_dtype": "float32", "storage_dtype": "uint8",
                "shape": ["H", "W", 4], "format": "rgba8srgb", "usage": "color_sampled",
            },
            {"kind": "camera", "name": "primary", "type": "CameraUBO"},
            {
                "kind": "buffer", "name": "lights", "type": "UniformBuffer",
                "dtype": "float32", "shape": ["N", 12],
            },
        ],
        "outputs": [
            {
                "kind": "image", "name": "out", "type": "image2D",
                "model_dtype": "float32", "storage_dtype": "uint8",
                "shape": ["H", "W", 4], "format": "rgba8srgb", "usage": "color_sampled",
            },
        ],
    }
    assert neural_runtime._EXECUTOR is cache_before
    assert neural_runtime._EXECUTOR_KEY == key_before

    with pytest.raises(SyntaxError):
        neural_runtime.describe("class NeuralPass(:\n    pass\n")
    with pytest.raises(ValueError, match="NeuralPass"):
        neural_runtime.describe("value = 1\n")
    with pytest.raises(TypeError, match="Pass"):
        neural_runtime.describe("class NeuralPass:\n    pass\n")
    with pytest.raises(RuntimeError, match="init failure"):
        neural_runtime.describe("""
from neurus.render.neural import Pass

class NeuralPass(Pass):
    def __init__(self):
        raise RuntimeError("init failure")
""")
    with pytest.raises(ValueError, match="source"):
        neural_runtime.describe("")


def test_runtime_dynamic_inputs_outputs_and_conditional_dtype(monkeypatch):
    matching_source = """
import torch
from neurus.render.neural import Pass

class NeuralPass(Pass):
    def __init__(self):
        super().__init__()
        self.def_input("image", shape=("H", "W", 4), dtype=torch.float16)
        self.def_output("outputImage", like="image")

    def forward(self, image):
        return image * 2
"""
    matching_layout = _port_layout(
        [{"name": "image", "kind": "image", "model_dtype": "float16"}],
        [{"name": "outputImage", "model_dtype": "float16", "storage_dtype": "float16"}],
    )
    source_tensor = torch.ones(2, 3, 4, dtype=torch.float16)
    output_tensor = torch.zeros_like(source_tensor)
    calls = []
    original_to = torch.Tensor.to

    def counting_to(tensor, *args, **kwargs):
        calls.append((args, kwargs))
        return original_to(tensor, *args, **kwargs)

    with monkeypatch.context() as patch:
        patch.setattr(torch.Tensor, "to", counting_to)
        result = neural_runtime.run(
            matching_source, "cpu", "0", matching_layout,
            DLPackProducer(source_tensor),
            DLPackProducer(output_tensor),
        )
    assert result == ""
    assert calls == []
    torch.testing.assert_close(output_tensor, source_tensor * 2)

    dynamic_source = """
import torch
from neurus.render.neural import Pass

class NeuralPass(Pass):
    def __init__(self):
        super().__init__()
        self.def_input("image", shape=("H", "W", 4), dtype=torch.float32, format="rgba16f")
        self.def_buffer_input("weights", shape=("N", 4), dtype=torch.float32)
        self.def_camera("camera")
        self.def_output("outputImage", shape=("H", "W", 4), dtype=torch.float32, format="rgba16f")

    def forward(self, image, weights, camera):
        return image * weights[0, 0] + camera.view_proj[0, 1]
"""
    dynamic_layout = _port_layout(
        [
            {"name": "image", "kind": "image", "model_dtype": "float32"},
            {"name": "weights", "kind": "buffer", "model_dtype": "float32"},
            {"name": "camera", "kind": "camera", "model_dtype": "float32"},
        ],
        [{"name": "outputImage", "model_dtype": "float32", "storage_dtype": "float16"}],
    )
    half_image = torch.full((2, 3, 4), 3.0, dtype=torch.float16)
    weights = torch.full((4, 4), 5.0, dtype=torch.float32)
    view_proj = torch.eye(4)
    view_proj[0, 1] = 7.0
    camera = _camera_producer(view_proj, torch.eye(4))
    target = torch.zeros(2, 3, 4, dtype=torch.float16)
    calls.clear()
    with monkeypatch.context() as patch:
        patch.setattr(torch.Tensor, "to", counting_to)
        result = neural_runtime.run(
            dynamic_source, "cpu", "0", dynamic_layout,
            DLPackProducer(half_image),
            DLPackProducer(weights),
            camera.__dlpack__(),
            DLPackProducer(target),
        )
    assert result == ""
    assert len(calls) == 3
    called_args = [args[0] if args else kwargs for args, kwargs in calls]
    assert called_args.count(torch.float32) == 1
    assert called_args.count(torch.device("cpu")) == 1
    assert called_args.count(torch.float16) == 1
    torch.testing.assert_close(target, torch.full_like(target, 22.0))


def test_runtime_multiple_cameras_and_ordered_producers():
    source = """
import torch
from neurus.render.neural import Pass

class NeuralPass(Pass):
    def __init__(self):
        super().__init__()
        self.def_input("image", shape=("H", "W", 4), dtype=torch.float16)
        self.def_camera("primary")
        self.def_buffer_input("weights", shape=("N", 4), dtype=torch.float32)
        self.def_camera("secondary")
        self.def_output("first", like="image")
        self.def_output("second", like="image")

    def forward(self, image, primary, weights, secondary):
        base = image.float() * weights[0, 0]
        return {
            "first": (base + primary.view_proj[0, 1] * 2.0).half(),
            "second": (base + secondary.view[1, 0] * 3.0).half(),
        }
"""
    layout = _port_layout(
        [
            {"name": "image", "kind": "image", "model_dtype": "float16"},
            {"name": "primary", "kind": "camera", "model_dtype": "float32"},
            {"name": "weights", "kind": "buffer", "model_dtype": "float32"},
            {"name": "secondary", "kind": "camera", "model_dtype": "float32"},
        ],
        [
            {"name": "first", "model_dtype": "float16", "storage_dtype": "float16"},
            {"name": "second", "model_dtype": "float16", "storage_dtype": "float16"},
        ],
    )
    image = torch.ones(2, 3, 4, dtype=torch.float16)
    weights = torch.full((4, 4), 5.0, dtype=torch.float32)
    primary_proj = torch.eye(4)
    primary_proj[0, 1] = 7.0
    primary_view = torch.eye(4)
    primary_view[1, 0] = 11.0
    secondary_proj = torch.eye(4)
    secondary_proj[0, 1] = 13.0
    secondary_view = torch.eye(4)
    secondary_view[1, 0] = 17.0
    primary_camera = _camera_producer(primary_proj, primary_view)
    secondary_camera = _camera_producer(secondary_proj, secondary_view)
    first = torch.zeros_like(image)
    second = torch.zeros_like(image)
    result = neural_runtime.run(
        source, "cpu", "0", layout,
        _cpu_external(image, 3, 2),
        primary_camera.__dlpack__(),
        DLPackProducer(weights),
        secondary_camera.__dlpack__(),
        DLPackProducer(first),
        DLPackProducer(second),
    )
    assert result == ""
    torch.testing.assert_close(first, torch.full_like(first, 19.0))
    torch.testing.assert_close(second, torch.full_like(second, 56.0))

    with pytest.raises(ValueError, match="producers"):
        neural_runtime.run(source, "cpu", "0", layout, *([None] * 5))
    with pytest.raises(ValueError, match="port_layout"):
        neural_runtime.run(source, "cpu", "0", "{", *([None] * 6))

    duplicate_layout = _port_layout(
        [
            {"name": "image", "kind": "image", "model_dtype": "float16"},
            {"name": "image", "kind": "image", "model_dtype": "float16"},
        ],
        [{"name": "first", "model_dtype": "float16", "storage_dtype": "float16"}],
    )
    with pytest.raises(ValueError, match="duplicate"):
        neural_runtime.run(source, "cpu", "0", duplicate_layout, *([None] * 3))

    bad_kind_layout = _port_layout(
        [{"name": "image", "kind": "texture", "model_dtype": "float16"}],
        [{"name": "first", "model_dtype": "float16", "storage_dtype": "float16"}],
    )
    with pytest.raises(ValueError, match="kind"):
        neural_runtime.run(source, "cpu", "0", bad_kind_layout, *([None] * 2))

    bad_output_layout = _port_layout(
        [{"name": "image", "kind": "image", "model_dtype": "float16"}],
        [{"name": "first", "model_dtype": "float16"}],
    )
    with pytest.raises(ValueError, match="storage_dtype"):
        neural_runtime.run(source, "cpu", "0", bad_output_layout, *([None] * 2))

    bad_dtype_layout = _port_layout(
        [{"name": "image", "kind": "image", "model_dtype": "not_a_dtype"}],
        [{"name": "first", "model_dtype": "float16", "storage_dtype": "float16"}],
    )
    with pytest.raises(ValueError, match="dtype"):
        neural_runtime.run(source, "cpu", "0", bad_dtype_layout, *([None] * 2))


def test_runtime_multi_image_camera_and_ssbo_ports():
    source = """
import torch
from neurus.render.neural import Pass

class NeuralPass(Pass):
    def __init__(self):
        super().__init__()
        self.def_input("color", shape=("H", "W", 4), dtype=torch.float32, format="rgba16f")
        self.def_input("aux", shape=("H", "W", 4), dtype=torch.float32, format="rgba16f")
        self.def_camera("camera")
        self.def_buffer_input(
            "pointLights", type="StorageBuffer", shape=("N", 12), dtype=torch.float32
        )
        self.def_output("outputImage", like="color")
        self.def_output("residual", like="color")

    def forward(self, color, aux, camera, pointLights):
        assert tuple(pointLights.shape) == (2, 12)
        scale = pointLights[:, 3].mean() * camera.view_proj[0, 1]
        total = color + aux + scale
        return {"outputImage": total, "residual": total * 2.0}
"""
    manifest = json.loads(neural_runtime.describe(source))
    assert [entry["name"] for entry in manifest["inputs"]] == [
        "color", "aux", "camera", "pointLights"]
    assert [entry["kind"] for entry in manifest["inputs"]] == [
        "image", "image", "camera", "buffer"]
    assert manifest["inputs"][3] == {
        "kind": "buffer", "name": "pointLights", "type": "StorageBuffer",
        "dtype": "float32", "shape": ["N", 12],
    }
    assert [entry["name"] for entry in manifest["outputs"]] == ["outputImage", "residual"]

    layout = _port_layout(
        [
            {"name": "color", "kind": "image", "model_dtype": "float32"},
            {"name": "aux", "kind": "image", "model_dtype": "float32"},
            {"name": "camera", "kind": "camera", "model_dtype": "float32"},
            {"name": "pointLights", "kind": "buffer", "model_dtype": "float32"},
        ],
        [
            {"name": "outputImage", "model_dtype": "float32", "storage_dtype": "float16"},
            {"name": "residual", "model_dtype": "float32", "storage_dtype": "float16"},
        ],
    )
    width, height = 2, 3
    color = torch.full((height, width, 4), 2.0, dtype=torch.float16)
    aux = torch.full((height, width, 4), 3.0, dtype=torch.float16)
    points = torch.ones((2, 12), dtype=torch.float32)
    points[:, 3] = torch.tensor([1.0, 3.0])
    view_proj = torch.eye(4)
    view_proj[0, 1] = 5.0
    camera = _camera_producer(view_proj, torch.eye(4))
    output = torch.zeros_like(color)
    residual = torch.zeros_like(color)

    result = neural_runtime.run(
        source, "cpu", "0", layout,
        _cpu_external(color, width, height),
        _cpu_external(aux, width, height),
        camera.__dlpack__(),
        DLPackProducer(points),
        _cpu_external(output, width, height),
        _cpu_external(residual, width, height),
    )
    assert result == ""
    torch.testing.assert_close(output, torch.full_like(output, 15.0))
    torch.testing.assert_close(residual, torch.full_like(residual, 30.0))
