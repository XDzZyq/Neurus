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
			EXPECT_NE(argument.managedTensor, nullptr);
			EXPECT_NE(argument.destroy, nullptr);
			auto* managed = static_cast<DLManagedTensor*>(argument.managedTensor);
			DLTensor tensor = managed->dl_tensor;
			tensors.push_back(tensor);
			shapes.push_back(std::vector<std::int64_t>(
				managed->dl_tensor.shape,
				managed->dl_tensor.shape + managed->dl_tensor.ndim));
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
	ASSERT_EQ(runtime.stringArgs.size(), 7u);
	EXPECT_EQ(runtime.stringArgs[0], std::string(request.source));
	EXPECT_EQ(runtime.stringArgs[1], "cpu");
	EXPECT_EQ(runtime.stringArgs[2], "0");
	EXPECT_EQ(runtime.stringArgs[3], "2");
	EXPECT_EQ(runtime.stringArgs[4], "2");
	EXPECT_EQ(runtime.stringArgs[5], "");
	EXPECT_EQ(runtime.stringArgs[6], "");
	ASSERT_EQ(runtime.tensors.size(), 2u);
	EXPECT_EQ(runtime.tensors[0].data, input.data());
	EXPECT_EQ(runtime.tensors[1].data, output.data());
	EXPECT_EQ(runtime.tensors[0].device.device_type, kDLCPU);
	EXPECT_EQ(runtime.tensors[0].device.device_id, 0);
	EXPECT_EQ(runtime.tensors[0].dtype.code, static_cast<std::uint8_t>(kDLFloat));
	EXPECT_EQ(runtime.tensors[0].dtype.bits, 16u);
	EXPECT_EQ(runtime.shapes[0], (std::vector<std::int64_t>{2, 2, 4}));
	EXPECT_EQ(runtime.shapes[1], (std::vector<std::int64_t>{2, 2, 4}));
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
	ASSERT_EQ(runtime.tensors.size(), 2u);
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
