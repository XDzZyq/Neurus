#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

#include "neural/NeuralExecutor.hpp"
#include "neurus_bridge/ExternalMemory.hpp"
#include "neurus_bridge/ExternalTensor.hpp"
#include "render_api/NeuralPassExecutor.hpp"
#include "script/PythonRuntime.hpp"

namespace neurus {
namespace {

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
				tensors.push_back(DLTensor{});
				shapes.emplace_back();
				continue;
			}
			EXPECT_NE(argument.destroy, nullptr);
			auto* managed = static_cast<DLManagedTensor*>(argument.managedTensor);
			DLTensor tensor = managed->dl_tensor;
			tensors.push_back(tensor);
			std::vector<std::int64_t> shape(
				managed->dl_tensor.shape,
				managed->dl_tensor.shape + managed->dl_tensor.ndim);
			shapes.push_back(shape);
			if (managed->dl_tensor.dtype.code == static_cast<std::uint8_t>(kDLFloat) &&
			    managed->dl_tensor.dtype.bits == 32)
			{
				std::size_t count = 1;
				for (const std::int64_t extent : shape)
					count *= static_cast<std::size_t>(extent);
				const auto* values = static_cast<const float*>(managed->dl_tensor.data);
				floats.assign(values, values + count);
			}
			argument.destroy(argument.managedTensor);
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
	std::vector<DLTensor> tensors;
	std::vector<std::vector<std::int64_t>> shapes;
	std::vector<float> floats;
	std::string failMessage;
};

bridge::ExternalMemoryView HostView(void* data, std::size_t size)
{
	return {bridge::ExternalMemoryKind::HostPointer,
	        static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(data)), size};
}

TEST(NeuralExecutor, ImportsExternalMemoryAndPassesDlpackProducersToPython)
{
	std::array<std::uint16_t, 2 * 2 * 4> input{};
	std::array<std::uint16_t, 2 * 2 * 4> output{};
	render::NeuralImageRequest request;
	request.source = "class NeuralPass:\n    pass\n";
	request.input = HostView(input.data(), sizeof(input));
	request.output = HostView(output.data(), sizeof(output));
	request.width = 2;
	request.height = 2;
	request.selection = bridge::BackendSelection{bridge::Backend::CPU, 0, {}};

	RecordingPythonRuntime runtime;
	neural::NeuralExecutor executor(runtime);
	EXPECT_NO_THROW(executor.RunNeuralImage(request));

	ASSERT_EQ(runtime.calls, 1);
	EXPECT_EQ(runtime.calledModule, "neurus.render.neural.runtime");
	EXPECT_EQ(runtime.calledFunction, "run");
	ASSERT_EQ(runtime.stringArgs.size(), 5u);
	EXPECT_EQ(runtime.stringArgs[0], std::string(request.source));
	EXPECT_EQ(runtime.stringArgs[1], "cpu");
	EXPECT_EQ(runtime.stringArgs[2], "0");
	EXPECT_EQ(runtime.stringArgs[3], "2");
	EXPECT_EQ(runtime.stringArgs[4], "2");
	ASSERT_EQ(runtime.tensors.size(), 3u);
	EXPECT_EQ(runtime.tensors[0].data, input.data());
	EXPECT_EQ(runtime.tensors[1].data, output.data());
	EXPECT_EQ(runtime.tensors[2].data, nullptr);
	EXPECT_EQ(runtime.tensors[0].device.device_type, kDLCPU);
	EXPECT_EQ(runtime.tensors[0].device.device_id, 0);
	EXPECT_EQ(runtime.tensors[0].dtype.code, static_cast<std::uint8_t>(kDLFloat));
	EXPECT_EQ(runtime.tensors[0].dtype.bits, 16u);
	EXPECT_EQ(runtime.shapes[0], (std::vector<std::int64_t>{2, 2, 4}));
	EXPECT_EQ(runtime.shapes[1], (std::vector<std::int64_t>{2, 2, 4}));
	EXPECT_TRUE(runtime.shapes[2].empty());
}

TEST(NeuralExecutor, PassesCameraAsCpuFloat32DlpackProducer)
{
	std::array<std::uint16_t, 4> input{};
	std::array<std::uint16_t, 4> output{};
	render::NeuralImageRequest request;
	request.source = "class NeuralPass:\n    pass\n";
	request.input = HostView(input.data(), sizeof(input));
	request.output = HostView(output.data(), sizeof(output));
	request.width = 1;
	request.height = 1;
	request.selection = bridge::BackendSelection{bridge::Backend::CPU, 0, {}};
	request.camera = render::NeuralCamera{};
	for (std::size_t index = 0; index < 16; ++index)
	{
		request.camera->viewProj[index] = static_cast<float>(index + 1);
		request.camera->view[index] = static_cast<float>(index + 101);
	}

	RecordingPythonRuntime runtime;
	neural::NeuralExecutor executor(runtime);
	EXPECT_NO_THROW(executor.RunNeuralImage(request));

	ASSERT_EQ(runtime.tensors.size(), 3u);
	EXPECT_NE(runtime.tensors[2].data, nullptr);
	EXPECT_EQ(runtime.tensors[2].device.device_type, kDLCPU);
	EXPECT_EQ(runtime.tensors[2].device.device_id, 0);
	EXPECT_EQ(runtime.tensors[2].dtype.code, static_cast<std::uint8_t>(kDLFloat));
	EXPECT_EQ(runtime.tensors[2].dtype.bits, 32u);
	EXPECT_EQ(runtime.shapes[2], (std::vector<std::int64_t>{2, 4, 4}));
	ASSERT_EQ(runtime.floats.size(), 32u);
	for (std::size_t index = 0; index < 16; ++index)
	{
		EXPECT_FLOAT_EQ(runtime.floats[index], request.camera->viewProj[index]);
		EXPECT_FLOAT_EQ(runtime.floats[16 + index], request.camera->view[index]);
	}
}

TEST(NeuralExecutor, WrapsPythonFailureAndStillReleasesImports)
{
	std::array<std::uint16_t, 4 * 4> input{};
	std::array<std::uint16_t, 4 * 4> output{};
	render::NeuralImageRequest request;
	request.source = "class NeuralPass:\n    pass\n";
	request.input = HostView(input.data(), sizeof(input));
	request.output = HostView(output.data(), sizeof(output));
	request.width = 1;
	request.height = 1;
	request.selection = bridge::BackendSelection{bridge::Backend::CPU, 0, {}};

	RecordingPythonRuntime runtime;
	runtime.failMessage = "python failure";
	neural::NeuralExecutor executor(runtime);
	try
	{
		executor.RunNeuralImage(request);
		FAIL() << "expected failure";
	}
	catch (const std::runtime_error& error)
	{
		EXPECT_NE(std::string(error.what()).find("NeuralPass: python failure"), std::string::npos);
	}
	EXPECT_EQ(runtime.calls, 1);
	ASSERT_EQ(runtime.tensors.size(), 3u);
	EXPECT_EQ(runtime.tensors[2].data, nullptr);
}

TEST(NeuralExecutor, RejectsMismatchedExternalMemoryKindBeforePython)
{
	std::array<std::uint16_t, 4 * 4> input{};
	std::array<std::uint16_t, 4 * 4> output{};
	render::NeuralImageRequest request;
	request.source = "class NeuralPass:\n    pass\n";
	request.input = {bridge::ExternalMemoryKind::OpaqueHandle, 1, sizeof(input)};
	request.output = HostView(output.data(), sizeof(output));
	request.width = 1;
	request.height = 1;
	request.selection = bridge::BackendSelection{bridge::Backend::CPU, 0, {}};

	RecordingPythonRuntime runtime;
	neural::NeuralExecutor executor(runtime);
	EXPECT_THROW(executor.RunNeuralImage(request), std::invalid_argument);
	EXPECT_EQ(runtime.calls, 0);
}

}  // namespace
}  // namespace neurus
