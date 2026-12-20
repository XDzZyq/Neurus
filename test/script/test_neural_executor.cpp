#include <gtest/gtest.h>

#include <nlohmann/json.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "neural/NeuralExecutor.hpp"
#include "neurus_bridge/ExternalMemory.hpp"
#include "render_api/NeuralPassExecutor.hpp"
#include "script/PythonRuntime.hpp"

namespace neurus {
namespace {

constexpr std::string_view kSource = "class NeuralPass:\n    pass\n";

struct RecordedTensor
{
	void* data = nullptr;
	int deviceType = 0;
	int deviceId = 0;
	std::uint8_t dtypeCode = 0;
	std::uint8_t dtypeBits = 0;
	std::uint16_t dtypeLanes = 0;
	std::vector<std::int64_t> shape;
	std::vector<float> floats;
};

class RecordingPythonRuntime final : public script::PythonRuntime
{
public:
	bool IsReady() const override { return ready; }

	std::string Call(std::string_view, std::string_view,
	                 std::span<const std::string>) override
	{
		return {};
	}

	std::string CallWithDLPack(std::string_view module, std::string_view function,
	                           std::span<const std::string> args,
	                           std::span<const script::PythonDLPackArgument> dlpackArgs) override
	{
		++calls;
		calledModule = std::string(module);
		calledFunction = std::string(function);
		stringArgs.assign(args.begin(), args.end());
		for (const auto& argument : dlpackArgs)
		{
			if (argument.managedTensor == nullptr)
			{
				EXPECT_EQ(argument.destroy, nullptr);
				tensors.push_back(RecordedTensor{});
				++nullCapsules;
				continue;
			}
			EXPECT_NE(argument.destroy, nullptr);
			auto* managed = static_cast<DLManagedTensor*>(argument.managedTensor);
			const DLTensor& tensor = managed->dl_tensor;
			RecordedTensor recorded;
			recorded.data = tensor.data;
			recorded.deviceType = tensor.device.device_type;
			recorded.deviceId = tensor.device.device_id;
			recorded.dtypeCode = tensor.dtype.code;
			recorded.dtypeBits = tensor.dtype.bits;
			recorded.dtypeLanes = tensor.dtype.lanes;
			recorded.shape.assign(tensor.shape, tensor.shape + tensor.ndim);
			if (tensor.dtype.code == static_cast<std::uint8_t>(kDLFloat) &&
			    tensor.dtype.bits == 32)
			{
				std::size_t count = 1;
				for (const std::int64_t extent : recorded.shape)
					count *= static_cast<std::size_t>(extent);
				const auto* values = static_cast<const float*>(tensor.data);
				recorded.floats.assign(values, values + count);
			}
			tensors.push_back(std::move(recorded));
			argument.destroy(argument.managedTensor);
			++destroyedCapsules;
		}
		if (!failMessage.empty())
			throw std::runtime_error(failMessage);
		return {};
	}

	bool ready = true;
	int calls = 0;
	std::string calledModule;
	std::string calledFunction;
	std::vector<std::string> stringArgs;
	std::vector<RecordedTensor> tensors;
	int destroyedCapsules = 0;
	int nullCapsules = 0;
	std::string failMessage;
};

bridge::ExternalMemoryView HostView(void* data, std::size_t size)
{
	return {bridge::ExternalMemoryKind::HostPointer,
	        static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(data)), size};
}

render::NeuralPassRequest MakeRequest()
{
	render::NeuralPassRequest request;
	request.source = kSource;
	request.selection = bridge::BackendSelection{bridge::Backend::CPU, 0, {}};
	return request;
}

render::NeuralInputBinding ImageInput(std::string_view name,
                                      bridge::ExternalMemoryView view,
                                      bridge::TensorSpec tensor,
                                      std::string_view modelDType)
{
	render::NeuralInputBinding binding;
	binding.name = name;
	binding.kind = render::NeuralBindingKind::Image;
	binding.view = view;
	binding.tensor = std::move(tensor);
	binding.modelDType = modelDType;
	return binding;
}

render::NeuralInputBinding CameraInput(std::string_view name,
                                       const render::NeuralCamera& camera,
                                       std::string_view modelDType = {})
{
	render::NeuralInputBinding binding;
	binding.name = name;
	binding.kind = render::NeuralBindingKind::Camera;
	binding.modelDType = modelDType;
	binding.camera = camera;
	return binding;
}

render::NeuralInputBinding BufferInput(std::string_view name,
                                       bridge::ExternalMemoryView view,
                                       bridge::TensorSpec tensor,
                                       std::string_view modelDType)
{
	render::NeuralInputBinding binding;
	binding.name = name;
	binding.kind = render::NeuralBindingKind::Buffer;
	binding.view = view;
	binding.tensor = std::move(tensor);
	binding.modelDType = modelDType;
	return binding;
}

render::NeuralOutputBinding Output(std::string_view name,
                                   bridge::ExternalMemoryView view,
                                   bridge::TensorSpec tensor,
                                   std::string_view modelDType)
{
	render::NeuralOutputBinding binding;
	binding.name = name;
	binding.view = view;
	binding.tensor = std::move(tensor);
	binding.modelDType = modelDType;
	return binding;
}

void ExpectTensor(const RecordingPythonRuntime& runtime, std::size_t index,
                  const std::vector<std::int64_t>& shape,
                  std::uint8_t dtypeCode, std::uint8_t dtypeBits)
{
	ASSERT_LT(index, runtime.tensors.size());
	const RecordedTensor& tensor = runtime.tensors[index];
	EXPECT_EQ(tensor.shape, shape);
	EXPECT_EQ(tensor.dtypeCode, dtypeCode);
	EXPECT_EQ(tensor.dtypeBits, dtypeBits);
	EXPECT_EQ(tensor.dtypeLanes, 1u);
	EXPECT_EQ(tensor.deviceType, static_cast<int>(kDLCPU));
	EXPECT_EQ(tensor.deviceId, 0);
}

TEST(NeuralExecutor, ImportsAllPortsInOrderAndBuildsPortLayout)
{
	std::array<std::uint16_t, 2 * 2 * 4> color{};
	std::array<std::uint16_t, 2 * 2 * 4> albedo{};
	std::array<std::uint32_t, 2 * 3> weights{};
	std::array<std::uint16_t, 2 * 2 * 4> outputA{};
	std::array<std::uint8_t, 2 * 2 * 4> outputB{};
	render::NeuralCamera camera;
	for (std::size_t index = 0; index < 16; ++index)
	{
		camera.viewProj[index] = static_cast<float>(index + 1);
		camera.view[index] = static_cast<float>(index + 101);
	}

	render::NeuralPassRequest request = MakeRequest();
	request.inputs.push_back(ImageInput("color", HostView(color.data(), sizeof(color)),
		bridge::TensorSpec{{2, 2, 4}, bridge::DType::Float16}, "float16"));
	request.inputs.push_back(ImageInput("albedo", HostView(albedo.data(), sizeof(albedo)),
		bridge::TensorSpec{{2, 2, 4}, bridge::DType::Float16}, "float16"));
	request.inputs.push_back(CameraInput("camera", camera, "float32"));
	request.inputs.push_back(BufferInput("weights", HostView(weights.data(), sizeof(weights)),
		bridge::TensorSpec{{2, 3}, bridge::DType::UInt32}, "uint32"));
	request.outputs.push_back(Output("outputA", HostView(outputA.data(), sizeof(outputA)),
		bridge::TensorSpec{{2, 2, 4}, bridge::DType::Float16}, "float16"));
	request.outputs.push_back(Output("outputB", HostView(outputB.data(), sizeof(outputB)),
		bridge::TensorSpec{{2, 2, 4}, bridge::DType::UInt8}, "float32"));

	RecordingPythonRuntime runtime;
	neural::NeuralExecutor executor(runtime);
	EXPECT_NO_THROW(executor.RunNeuralPass(request));

	ASSERT_EQ(runtime.calls, 1);
	EXPECT_EQ(runtime.calledModule, "neurus.render.neural.runtime");
	EXPECT_EQ(runtime.calledFunction, "run");
	ASSERT_EQ(runtime.stringArgs.size(), 4u);
	EXPECT_EQ(runtime.stringArgs[0], std::string(kSource));
	EXPECT_EQ(runtime.stringArgs[1], "cpu");
	EXPECT_EQ(runtime.stringArgs[2], "0");

	const nlohmann::json expectedLayout = {
		{"inputs", nlohmann::json::array({
			nlohmann::json{{"name", "color"}, {"kind", "image"}, {"model_dtype", "float16"}},
			nlohmann::json{{"name", "albedo"}, {"kind", "image"}, {"model_dtype", "float16"}},
			nlohmann::json{{"name", "camera"}, {"kind", "camera"}, {"model_dtype", "float32"}},
			nlohmann::json{{"name", "weights"}, {"kind", "buffer"}, {"model_dtype", "uint32"}},
		})},
		{"outputs", nlohmann::json::array({
			nlohmann::json{{"name", "outputA"}, {"model_dtype", "float16"},
			               {"storage_dtype", "float16"}},
			nlohmann::json{{"name", "outputB"}, {"model_dtype", "float32"},
			               {"storage_dtype", "uint8"}},
		})},
	};
	EXPECT_EQ(nlohmann::json::parse(runtime.stringArgs[3]), expectedLayout);

	ASSERT_EQ(runtime.tensors.size(), 6u);
	EXPECT_EQ(runtime.tensors[0].data, color.data());
	EXPECT_EQ(runtime.tensors[1].data, albedo.data());
	EXPECT_NE(runtime.tensors[2].data, nullptr);
	EXPECT_EQ(runtime.tensors[3].data, weights.data());
	EXPECT_EQ(runtime.tensors[4].data, outputA.data());
	EXPECT_EQ(runtime.tensors[5].data, outputB.data());
	ExpectTensor(runtime, 0, {2, 2, 4}, static_cast<std::uint8_t>(kDLFloat), 16);
	ExpectTensor(runtime, 1, {2, 2, 4}, static_cast<std::uint8_t>(kDLFloat), 16);
	ExpectTensor(runtime, 2, {2, 4, 4}, static_cast<std::uint8_t>(kDLFloat), 32);
	ExpectTensor(runtime, 3, {2, 3}, static_cast<std::uint8_t>(kDLUInt), 32);
	ExpectTensor(runtime, 4, {2, 2, 4}, static_cast<std::uint8_t>(kDLFloat), 16);
	ExpectTensor(runtime, 5, {2, 2, 4}, static_cast<std::uint8_t>(kDLUInt), 8);

	ASSERT_EQ(runtime.tensors[2].floats.size(), 32u);
	for (std::size_t index = 0; index < 16; ++index)
	{
		EXPECT_FLOAT_EQ(runtime.tensors[2].floats[index], camera.viewProj[index]);
		EXPECT_FLOAT_EQ(runtime.tensors[2].floats[16 + index], camera.view[index]);
	}
	EXPECT_EQ(runtime.destroyedCapsules, 6);
	EXPECT_EQ(runtime.nullCapsules, 0);
}

TEST(NeuralExecutor, PassesModelDtypeSeparateFromStorageDtype)
{
	std::array<std::uint16_t, 4> input{};
	std::array<std::uint16_t, 4> output{};
	render::NeuralPassRequest request = MakeRequest();
	request.inputs.push_back(ImageInput("color", HostView(input.data(), sizeof(input)),
		bridge::TensorSpec{{1, 1, 4}, bridge::DType::Float16}, "float32"));
	request.outputs.push_back(Output("result", HostView(output.data(), sizeof(output)),
		bridge::TensorSpec{{1, 1, 4}, bridge::DType::Float16}, "float32"));

	RecordingPythonRuntime runtime;
	neural::NeuralExecutor executor(runtime);
	EXPECT_NO_THROW(executor.RunNeuralPass(request));

	ASSERT_EQ(runtime.calls, 1);
	ASSERT_EQ(runtime.stringArgs.size(), 4u);
	const nlohmann::json layout = nlohmann::json::parse(runtime.stringArgs[3]);
	ASSERT_EQ(layout["inputs"].size(), 1u);
	EXPECT_EQ(layout["inputs"][0]["name"], "color");
	EXPECT_EQ(layout["inputs"][0]["kind"], "image");
	EXPECT_EQ(layout["inputs"][0]["model_dtype"], "float32");
	ASSERT_EQ(layout["outputs"].size(), 1u);
	EXPECT_EQ(layout["outputs"][0]["name"], "result");
	EXPECT_EQ(layout["outputs"][0]["model_dtype"], "float32");
	EXPECT_EQ(layout["outputs"][0]["storage_dtype"], "float16");

	ASSERT_EQ(runtime.tensors.size(), 2u);
	ExpectTensor(runtime, 0, {1, 1, 4}, static_cast<std::uint8_t>(kDLFloat), 16);
	ExpectTensor(runtime, 1, {1, 1, 4}, static_cast<std::uint8_t>(kDLFloat), 16);
	EXPECT_EQ(runtime.destroyedCapsules, 2);
}

TEST(NeuralExecutor, RejectsWrongMemoryKindOrEmptyViewBeforePython)
{
	std::array<std::uint16_t, 4> image{};
	std::array<std::uint32_t, 2> buffer{};
	std::array<std::uint16_t, 4> output{};
	const bridge::TensorSpec imageSpec{{1, 1, 4}, bridge::DType::Float16};
	const bridge::TensorSpec bufferSpec{{2}, bridge::DType::UInt32};

	RecordingPythonRuntime runtime;
	neural::NeuralExecutor executor(runtime);
	const auto expectRejected = [&](const render::NeuralPassRequest& request,
	                                const std::string& expected)
	{
		try
		{
			executor.RunNeuralPass(request);
			FAIL() << "expected Bridge import validation to reject the request";
		}
		catch (const std::invalid_argument& error)
		{
			const std::string message = error.what();
			EXPECT_NE(message.find(expected), std::string::npos) << message;
		}
		EXPECT_EQ(runtime.calls, 0);
		EXPECT_EQ(runtime.tensors.size(), 0u);
	};

	// Bridge import rejects a wrong external-memory kind for the CPU backend.
	{
		render::NeuralPassRequest request = MakeRequest();
		request.inputs.push_back(ImageInput("color",
			{bridge::ExternalMemoryKind::OpaqueHandle, 1, sizeof(image)},
			imageSpec, "float16"));
		request.outputs.push_back(Output("result", HostView(output.data(), sizeof(output)),
			imageSpec, "float16"));
		expectRejected(request, "CPU external-memory import requires kind='host'");
	}
	// Bridge import rejects an empty host allocation.
	{
		render::NeuralPassRequest request = MakeRequest();
		request.inputs.push_back(BufferInput("weights",
			HostView(buffer.data(), 0), bufferSpec, "uint32"));
		request.outputs.push_back(Output("result", HostView(output.data(), sizeof(output)),
			imageSpec, "float16"));
		expectRejected(request, "Host external-memory tensor requires a nonzero allocation size");
	}
	// Bridge import rejects an empty host pointer.
	{
		render::NeuralPassRequest request = MakeRequest();
		request.inputs.push_back(ImageInput("color", HostView(image.data(), sizeof(image)),
			imageSpec, "float16"));
		request.outputs.push_back(Output("result",
			{bridge::ExternalMemoryKind::HostPointer, 0, sizeof(output)},
			imageSpec, "float16"));
		expectRejected(request, "Host external-memory tensor requires a nonzero pointer");
	}
	// Bridge import rejects a host-pointer view on the CUDA backend.
	{
		render::NeuralPassRequest request = MakeRequest();
		request.selection = bridge::BackendSelection{bridge::Backend::CUDA, 0, {}};
		request.inputs.push_back(ImageInput("color", HostView(image.data(), sizeof(image)),
			imageSpec, "float16"));
		request.outputs.push_back(Output("result",
			{bridge::ExternalMemoryKind::OpaqueHandle, 1, sizeof(output)},
			imageSpec, "float16"));
		expectRejected(request, "CUDA external-memory import requires kind='opaque'");
	}
	// The executor still rejects an invalid backend selection before import.
	{
		render::NeuralPassRequest request = MakeRequest();
		request.selection = bridge::BackendSelection{bridge::Backend::CUDA, -1, {}};
		request.inputs.push_back(ImageInput("color",
			{bridge::ExternalMemoryKind::OpaqueHandle, 1, sizeof(image)},
			imageSpec, "float16"));
		request.outputs.push_back(Output("result",
			{bridge::ExternalMemoryKind::OpaqueHandle, 1, sizeof(output)},
			imageSpec, "float16"));
		expectRejected(request, "CUDA backend selection requires a nonnegative device index");
	}
	// Bridge validation rejects a CPU selection with a nonzero device index.
	{
		render::NeuralPassRequest request = MakeRequest();
		request.selection = bridge::BackendSelection{bridge::Backend::CPU, 1, {}};
		request.inputs.push_back(ImageInput("color", HostView(image.data(), sizeof(image)),
			imageSpec, "float16"));
		request.outputs.push_back(Output("result", HostView(output.data(), sizeof(output)),
			imageSpec, "float16"));
		expectRejected(request, "CPU backend selection requires device index 0");
	}
}

TEST(NeuralExecutor, FailureStillDestroysAllCapsules)
{
	std::array<std::uint16_t, 4> input{};
	std::array<std::uint32_t, 4> buffer{};
	std::array<std::uint16_t, 4> output{};
	render::NeuralPassRequest request = MakeRequest();
	request.inputs.push_back(ImageInput("image", HostView(input.data(), sizeof(input)),
		bridge::TensorSpec{{1, 1, 4}, bridge::DType::Float16}, "float16"));
	request.inputs.push_back(CameraInput("camera", render::NeuralCamera{}, "float32"));
	request.inputs.push_back(BufferInput("weights", HostView(buffer.data(), sizeof(buffer)),
		bridge::TensorSpec{{4}, bridge::DType::UInt32}, "uint32"));
	request.outputs.push_back(Output("output", HostView(output.data(), sizeof(output)),
		bridge::TensorSpec{{1, 1, 4}, bridge::DType::Float16}, "float16"));

	RecordingPythonRuntime runtime;
	runtime.failMessage = "python failure";
	neural::NeuralExecutor executor(runtime);
	try
	{
		executor.RunNeuralPass(request);
		FAIL() << "expected failure";
	}
	catch (const std::runtime_error& error)
	{
		EXPECT_NE(std::string(error.what()).find("NeuralPass: python failure"),
		          std::string::npos);
	}
	EXPECT_EQ(runtime.calls, 1);
	ASSERT_EQ(runtime.tensors.size(), 4u);
	EXPECT_EQ(runtime.destroyedCapsules, 4);
	EXPECT_EQ(runtime.nullCapsules, 0);
	EXPECT_NE(runtime.tensors[0].data, nullptr);
	EXPECT_NE(runtime.tensors[1].data, nullptr);
	EXPECT_EQ(runtime.tensors[2].data, buffer.data());
	EXPECT_NE(runtime.tensors[3].data, nullptr);
}

TEST(NeuralExecutor, RejectsZeroSizeTensorSpecsBeforeImport)
{
	std::array<std::uint16_t, 4> image{};
	std::array<std::uint32_t, 4> buffer{};
	std::array<std::uint16_t, 4> output{};
	const bridge::TensorSpec imageSpec{{1, 1, 4}, bridge::DType::Float16};
	const bridge::TensorSpec zeroBufferSpec{{0, 3}, bridge::DType::UInt32};
	const bridge::TensorSpec zeroOutputSpec{{1, 1, 0}, bridge::DType::Float16};

	RecordingPythonRuntime runtime;
	neural::NeuralExecutor executor(runtime);
	const auto expectRejected = [&](const render::NeuralPassRequest& request)
	{
		EXPECT_THROW(executor.RunNeuralPass(request), std::invalid_argument);
		EXPECT_EQ(runtime.calls, 0);
	};

	{
		render::NeuralPassRequest request = MakeRequest();
		request.inputs.push_back(ImageInput("color", HostView(image.data(), sizeof(image)),
			imageSpec, "float16"));
		request.inputs.push_back(BufferInput("weights",
			HostView(buffer.data(), sizeof(buffer)), zeroBufferSpec, "uint32"));
		request.outputs.push_back(Output("result", HostView(output.data(), sizeof(output)),
			imageSpec, "float16"));
		expectRejected(request);
	}
	{
		render::NeuralPassRequest request = MakeRequest();
		request.selection = bridge::BackendSelection{bridge::Backend::CUDA, 0, {}};
		request.inputs.push_back(BufferInput("weights",
			{bridge::ExternalMemoryKind::OpaqueHandle, 1, sizeof(buffer)},
			zeroBufferSpec, "uint32"));
		request.outputs.push_back(Output("result",
			{bridge::ExternalMemoryKind::OpaqueHandle, 1, sizeof(output)},
			imageSpec, "float16"));
		expectRejected(request);
	}
	{
		render::NeuralPassRequest request = MakeRequest();
		request.inputs.push_back(ImageInput("color", HostView(image.data(), sizeof(image)),
			imageSpec, "float16"));
		request.outputs.push_back(Output("result", HostView(output.data(), sizeof(output)),
			zeroOutputSpec, "float16"));
		expectRejected(request);
	}
}

TEST(NeuralExecutor, RejectsDuplicateOrEmptyPortNames)
{
	std::array<std::uint16_t, 4> first{};
	std::array<std::uint16_t, 4> second{};
	std::array<std::uint32_t, 2> buffer{};
	std::array<std::uint16_t, 4> output{};
	const bridge::TensorSpec imageSpec{{1, 1, 4}, bridge::DType::Float16};
	const bridge::TensorSpec bufferSpec{{2}, bridge::DType::UInt32};

	RecordingPythonRuntime runtime;
	neural::NeuralExecutor executor(runtime);
	const auto expectRejected = [&](const render::NeuralPassRequest& request)
	{
		EXPECT_THROW(executor.RunNeuralPass(request), std::invalid_argument);
		EXPECT_EQ(runtime.calls, 0);
	};
	const auto addOutput = [&](render::NeuralPassRequest& request, std::string_view name)
	{
		request.outputs.push_back(Output(name, HostView(output.data(), sizeof(output)),
			imageSpec, "float16"));
	};

	{
		render::NeuralPassRequest request = MakeRequest();
		request.inputs.push_back(ImageInput("color", HostView(first.data(), sizeof(first)),
			imageSpec, "float16"));
		request.inputs.push_back(ImageInput("color", HostView(second.data(), sizeof(second)),
			imageSpec, "float16"));
		addOutput(request, "result");
		expectRejected(request);
	}
	{
		render::NeuralPassRequest request = MakeRequest();
		request.inputs.push_back(ImageInput("color", HostView(first.data(), sizeof(first)),
			imageSpec, "float16"));
		request.outputs.push_back(Output("result", HostView(output.data(), sizeof(output)),
			imageSpec, "float16"));
		request.outputs.push_back(Output("result", HostView(output.data(), sizeof(output)),
			imageSpec, "float16"));
		expectRejected(request);
	}
	{
		render::NeuralPassRequest request = MakeRequest();
		request.inputs.push_back(ImageInput("shared", HostView(first.data(), sizeof(first)),
			imageSpec, "float16"));
		request.inputs.push_back(BufferInput("shared", HostView(buffer.data(), sizeof(buffer)),
			bufferSpec, "uint32"));
		addOutput(request, "result");
		expectRejected(request);
	}
	{
		render::NeuralPassRequest request = MakeRequest();
		request.inputs.push_back(ImageInput("", HostView(first.data(), sizeof(first)),
			imageSpec, "float16"));
		addOutput(request, "result");
		expectRejected(request);
	}
	{
		render::NeuralPassRequest request = MakeRequest();
		request.inputs.push_back(ImageInput("color", HostView(first.data(), sizeof(first)),
			imageSpec, "float16"));
		addOutput(request, "");
		expectRejected(request);
	}

	render::NeuralPassRequest allowed = MakeRequest();
	allowed.inputs.push_back(ImageInput("same", HostView(first.data(), sizeof(first)),
		imageSpec, "float16"));
	addOutput(allowed, "same");
	EXPECT_NO_THROW(executor.RunNeuralPass(allowed));
	EXPECT_EQ(runtime.calls, 1);
}

TEST(NeuralExecutor, MakeHooksExposeSynchronizeCallbacks)
{
	RecordingPythonRuntime runtime;
	neural::NeuralExecutor executor(runtime);
	const render::NeuralPassExecutor hooks = executor.MakeHooks();
	EXPECT_TRUE(static_cast<bool>(hooks.resolveBackend));
	EXPECT_TRUE(static_cast<bool>(hooks.isAvailable));
	EXPECT_TRUE(static_cast<bool>(hooks.run));
	EXPECT_TRUE(static_cast<bool>(hooks.synchronize));
	EXPECT_TRUE(static_cast<bool>(hooks.synchronizePrevious));
	EXPECT_NO_THROW(hooks.synchronize());
	EXPECT_NO_THROW(hooks.synchronizePrevious());
}

}  // namespace
}  // namespace neurus
