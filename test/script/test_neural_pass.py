import struct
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


class PositionPass(Pass):
    def __init__(self):
        super().__init__()
        self.def_input("pos", shape=("H", "W", 3))
        self.def_output("deep_pos", like="pos")
        self.nn = nn.Sequential(nn.Linear(3, 8), nn.ReLU(), nn.Linear(8, 3))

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
    buffer = NeurusBridge().allocate((2, 4, 3))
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
        executor.execute(pos=torch.zeros(2, 3, 3, dtype=torch.float64))
    with pytest.raises(ValueError, match="input pos.*shape"):
        executor.execute(pos=torch.zeros(2, 3, 4))
    with pytest.raises(ValueError, match="input ports"):
        executor.execute(other=torch.zeros(2, 3, 3))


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
        PassExecutor(Broken()).execute(pos=torch.zeros(2, 3, 3))


def test_hook_output_is_validated():
    model = PositionPass()
    model.register_forward_hook(lambda _module, _args, output: output.double())
    with pytest.raises(ValueError, match="output deep_pos.*dtype"):
        PassExecutor(model).execute(pos=torch.zeros(1, 1, 3))


def test_symbols_across_inputs_and_outputs():
    class Pair(Pass):
        def __init__(self):
            super().__init__()
            self.def_input("a", shape=("N", 3))
            self.def_input("b", shape=("N", 3))
            self.def_output("sum", like="a")
            self.def_output("difference", like="a")

        def forward(self, a, b):
            return {"sum": a + b, "difference": a - b}

    executor = PassExecutor(Pair())
    with pytest.raises(ValueError, match="input b.*shape"):
        executor.execute(a=torch.zeros(2, 3), b=torch.zeros(4, 3))
    outputs = executor.execute(a=torch.ones(2, 3), b=torch.ones(2, 3))
    torch.testing.assert_close(torch.from_dlpack(outputs["sum"]), torch.full((2, 3), 2.0))


def test_noncontiguous_output_and_retained_generation():
    class Transpose(Pass):
        def __init__(self):
            super().__init__()
            self.def_input("x", shape=("H", "W"))
            self.def_output("y", shape=("W", "H"))

        def forward(self, x):
            return x.T

    executor = PassExecutor(Transpose())
    first = torch.from_dlpack(executor.execute(x=torch.arange(6.0).reshape(2, 3))["y"])
    second = executor.execute(x=torch.zeros(5, 7))
    assert tuple(torch.from_dlpack(second["y"]).shape) == (7, 5)
    torch.testing.assert_close(first, torch.arange(6.0).reshape(2, 3).T)


def test_exceptions_propagate_and_subsequent_run_works():
    class Sometimes(Pass):
        def __init__(self):
            super().__init__()
            self.fail = True
            self.def_input("x", shape=(1,))
            self.def_output("y", like="x")

        def forward(self, x):
            if self.fail:
                raise RuntimeError("intentional forward failure")
            return x

    model = Sometimes()
    executor = PassExecutor(model)
    with pytest.raises(RuntimeError, match="intentional"):
        executor.execute(x=torch.ones(1))
    model.fail = False
    assert torch.from_dlpack(executor.execute(x=torch.ones(1))["y"]).item() == 1


def test_training_mode_is_not_changed_and_executor_disables_autograd():
    model = PositionPass().train()
    result = PassExecutor(model).execute(pos=torch.ones(2, 3, 3, requires_grad=True))
    assert model.training
    assert not torch.from_dlpack(result["deep_pos"]).requires_grad
    # Outside the executor it remains a normal differentiable nn.Module.
    model(torch.ones(2, 3, 3)).sum().backward()
    assert model.nn[0].weight.grad is not None


@pytest.mark.skipif(not torch.cuda.is_available(), reason="CUDA device unavailable")
def test_execute_into_cuda_buffers_keeps_model_and_output_on_gpu():
    device = torch.device("cuda", 0)
    model = PositionPass().to(device).eval()
    source = torch.randn(2, 4, 3, device=device)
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
    source = torch.randn(2, 4, 3)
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
        executor.execute_into(outputs={"deep_pos": torch.empty(1, 4, 3)}, pos=source)


def test_execute_into_rejects_invalid_forward_result_before_copy():
    class WrongResult(PositionPass):
        def forward(self, pos):
            return pos.double()

    target = torch.full((2, 4, 3), 7.0)
    with pytest.raises(ValueError, match="output deep_pos.*dtype"):
        PassExecutor(WrongResult()).execute_into(
            outputs={"deep_pos": target}, pos=torch.zeros_like(target))
    torch.testing.assert_close(target, torch.full_like(target, 7.0))


def test_meta_device_rejected_without_silent_transfer():
    with pytest.raises(ValueError, match="Model state"):
        PassExecutor(PositionPass().to("meta")).execute(pos=torch.zeros(1, 1, 3))
    with pytest.raises(ValueError, match="expected device cpu"):
        PassExecutor(PositionPass()).execute(pos=torch.empty(1, 1, 3, device="meta"))


def test_declarations_are_validated_and_externally_readonly():
    model = PositionPass()
    with pytest.raises(ValueError, match="Duplicate"):
        model.def_input("pos", shape=(1,))
    with pytest.raises(ValueError, match="Unknown input"):
        model.def_output("other", like="missing")
    with pytest.raises(ValueError, match="cannot be combined"):
        model.def_output("other", like="pos", shape=(1,))
    with pytest.raises(TypeError):
        model.input_specs["other"] = TensorSpec((1,))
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

    with pytest.raises(ValueError, match="camera"):
        Pass().def_camera("view")

    conflict = Pass()
    conflict.def_input("camera", shape=(1,))
    with pytest.raises(ValueError, match="conflict"):
        conflict.def_camera()

    reverse = Pass()
    reverse.def_camera()
    with pytest.raises(ValueError, match="conflict"):
        reverse.def_input("camera", shape=(1,))
    with pytest.raises(ValueError, match="conflict"):
        reverse.def_output("camera", shape=(1,))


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
        PassExecutor(PositionPass()).execute(pos=torch.zeros(2, 3, 3), camera=camera)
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
            outputs={"deep_pos": torch.empty(2, 3, 3)},
            pos=torch.zeros(2, 3, 3),
            camera=camera,
        )


from neurus.render.neural import runtime as neural_runtime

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


def _cpu_external(tensor, width, height):
    return select_backend("cpu", bytes(16)).import_external_memory(
        tensor.data_ptr(), tensor.numel() * 2,
        (height, width, 4), "float16", "host"
    )


def _run_cpu_external(source, width=2, height=3, camera_view_proj_hex="",
                      camera_view_hex="", as_capsules=False):
    source_tensor = torch.randn(height, width, 4, dtype=torch.float16)
    output_tensor = torch.zeros_like(source_tensor)
    input_producer = _cpu_external(source_tensor, width, height)
    output_producer = _cpu_external(output_tensor, width, height)
    if as_capsules:
        input_producer = input_producer.__dlpack__()
        output_producer = output_producer.__dlpack__()
    result = neural_runtime.run(
        source, "cpu", "0", str(width), str(height),
        camera_view_proj_hex, camera_view_hex,
        input_producer, output_producer)
    assert result == ""
    return source_tensor, output_tensor


def test_runtime_cpu_external_execution_and_model_cache():
    assert neural_runtime.cuda_device_count().isdigit()
    source, output = _run_cpu_external(_SCALE_SOURCE)
    torch.testing.assert_close(output, source * 2)
    source2, output2 = _run_cpu_external(_SCALE_SOURCE, width=1, height=2)
    torch.testing.assert_close(output2, source2 * 2)

    other_source = _SCALE_SOURCE.replace("image * 2", "image * 3")
    source3, output3 = _run_cpu_external(other_source)
    torch.testing.assert_close(output3, source3 * 3)

    capsule_source, capsule_output = _run_cpu_external(_SCALE_SOURCE, as_capsules=True)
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


def _encode_camera_matrix(matrix):
    # CameraUBO stores GLSL column-major floats; C++ hex-encodes their
    # little-endian bytes.
    column_major = matrix.reshape(4, 4).t().contiguous()
    return struct.pack("<16f", *column_major.flatten().tolist()).hex()


def test_runtime_camera_hex_decodes_mathematical_row_major_matrices():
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
    source, output = _run_cpu_external(
        _CAMERA_SOURCE,
        camera_view_proj_hex=_encode_camera_matrix(view_proj),
        camera_view_hex=_encode_camera_matrix(view),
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
    identity_hex = _encode_camera_matrix(torch.eye(4))
    base = [_SCALE_SOURCE, "cpu", "0", "1", "1"]
    with pytest.raises(ValueError, match="both"):
        neural_runtime.run(*base, identity_hex, "", input_producer, output_producer)
    with pytest.raises(ValueError, match="both"):
        neural_runtime.run(*base, "", identity_hex, input_producer, output_producer)
    with pytest.raises(ValueError, match="hexadecimal"):
        neural_runtime.run(*base, "00", identity_hex, input_producer, output_producer)
    with pytest.raises(ValueError, match="hexadecimal"):
        neural_runtime.run(*base, "zz" * 64, identity_hex, input_producer, output_producer)
    with pytest.raises(ValueError, match="string"):
        neural_runtime.run(*base, 123, identity_hex, input_producer, output_producer)
    with pytest.raises(ValueError, match="string"):
        neural_runtime.run(*base, identity_hex, None, input_producer, output_producer)
    with pytest.raises(ValueError, match="not declared"):
        neural_runtime.run(*base, identity_hex, identity_hex, input_producer, output_producer)


def test_runtime_argument_validation():
    assert neural_runtime.cuda_device_count().isdigit()

    source = torch.randn(1, 1, 4, dtype=torch.float16)
    output = torch.zeros_like(source)
    input_producer = _cpu_external(source, 1, 1)
    output_producer = _cpu_external(output, 1, 1)
    base = [_SCALE_SOURCE, "cpu", "0", "1", "1", "", "", input_producer, output_producer]
    mutation_cases = [
        (0, "", "source"),
        (1, "metal", "backend"),
        (2, "-2", "device_index"),
        (2, "bogus", "device_index"),
        (3, "0", "width"),
        (4, "0", "height"),
    ]
    for index, value, match in mutation_cases:
        args = list(base)
        args[index] = value
        with pytest.raises(ValueError, match=match):
            neural_runtime.run(*args)


def test_runtime_rejects_tensor_contract_mismatches():
    source = torch.randn(2, 2, 4, dtype=torch.float16)
    output = torch.zeros_like(source)
    input_producer = _cpu_external(source, 2, 2)
    output_producer = _cpu_external(output, 2, 2)
    with pytest.raises(ValueError, match="image: expected shape"):
        neural_runtime.run(
            _SCALE_SOURCE, "cpu", "0", "1", "1", "", "",
            input_producer, output_producer)
    float_output = DLPackProducer(torch.zeros(1, 1, 4, dtype=torch.float32))
    with pytest.raises(ValueError, match="outputImage: expected dtype"):
        neural_runtime.run(
            _SCALE_SOURCE, "cpu", "0", "1", "1", "", "",
            _cpu_external(torch.zeros(1, 1, 4, dtype=torch.float16), 1, 1),
            float_output)


def test_runtime_propagates_forward_errors_and_recovers():
    failing = _SCALE_SOURCE.replace("return image * 2", "raise RuntimeError('boom')")
    with pytest.raises(RuntimeError, match="boom"):
        _run_cpu_external(failing)
    source, output = _run_cpu_external(_SCALE_SOURCE)
    torch.testing.assert_close(output, source * 2)
