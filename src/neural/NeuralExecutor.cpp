/**
 * @file NeuralExecutor.cpp
 * @brief Backend selection and neural image execution over the Python runtime.
 */

#include "neural/NeuralExecutor.hpp"

#include <array>
#include <bit>
#include <charconv>
#include <cstdint>
#include <exception>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>

#include "core/Log.hpp"
#include "neurus_bridge/Import.hpp"

namespace neurus::neural
{
namespace
{

constexpr const char* kRuntimeModule = "neurus.render.neural.runtime";

std::string MatrixHex(const std::array<float, 16>& matrix)
{
	static constexpr char kDigits[] = "0123456789abcdef";
	std::string text;
	text.reserve(matrix.size() * 8);
	for (const float value : matrix)
	{
		const std::uint32_t bits = std::bit_cast<std::uint32_t>(value);
		for (int shift = 0; shift < 32; shift += 8)
		{
			const std::uint8_t byte = static_cast<std::uint8_t>(bits >> shift);
			text.push_back(kDigits[byte >> 4]);
			text.push_back(kDigits[byte & 0x0f]);
		}
	}
	return text;
}

void DestroyManagedTensor(void* tensor)
{
	auto* managed = static_cast<DLManagedTensor*>(tensor);
	managed->deleter(managed);
}

/// @brief Temporarily owns an exported DLPack tensor until PythonRuntime takes it.
class ExportedManagedTensor
{
public:
	explicit ExportedManagedTensor(DLManagedTensor* tensor) : m_tensor(tensor) {}
	~ExportedManagedTensor()
	{
		if (m_tensor)
			m_tensor->deleter(m_tensor);
	}

	ExportedManagedTensor(const ExportedManagedTensor&) = delete;
	ExportedManagedTensor& operator=(const ExportedManagedTensor&) = delete;

	DLManagedTensor* Release()
	{
		return std::exchange(m_tensor, nullptr);
	}

private:
	DLManagedTensor* m_tensor;
};

}  // namespace

NeuralExecutor::NeuralExecutor(script::PythonRuntime& runtime)
	: m_runtime(runtime)
{
}

NeuralExecutor::~NeuralExecutor() = default;

int NeuralExecutor::TorchCUDADeviceCount()
{
	if (!m_runtime.IsReady())
		return 0;
	{
		std::lock_guard lock(m_cacheMutex);
		if (m_torchCUDACountCached)
			return m_torchCUDADeviceCount;
	}

	int count = 0;
	try
	{
		const std::array<std::string, 0> args{};
		const std::string result = m_runtime.Call(kRuntimeModule, "cuda_device_count", args);
		int parsed = 0;
		const auto [end, error] = std::from_chars(
			result.data(), result.data() + result.size(), parsed);
		if (error == std::errc{} && end == result.data() + result.size() && parsed >= 0)
			count = parsed;
		else
			NEURUS_ERR("NeuralExecutor: malformed torch CUDA device count '" << result << "'");
	}
	catch (const std::exception& error)
	{
		NEURUS_ERR("NeuralExecutor: torch CUDA capability probe failed: " << error.what());
	}

	{
		std::lock_guard lock(m_cacheMutex);
		m_torchCUDACountCached = true;
		m_torchCUDADeviceCount = count;
	}
	return count;
}

bridge::BackendSelection NeuralExecutor::ResolveBackend(
	bridge::BackendPreference preference, const bridge::DeviceUUID& deviceUUID)
{
	const bool runtimeReady = m_runtime.IsReady();
	{
		std::lock_guard lock(m_cacheMutex);
		if (m_cache && m_cache->preference == preference &&
		    m_cache->deviceUUID == deviceUUID && m_cache->runtimeReady == runtimeReady)
		{
			return m_cache->selection;
		}
	}

	bridge::BackendSelection selection{bridge::Backend::CPU, 0, deviceUUID};
	if (runtimeReady)
	{
		const auto selected = bridge::SelectBackend(preference, deviceUUID);
		if (selected && selected->backend == bridge::Backend::CUDA)
		{
			const int torchDeviceCount = TorchCUDADeviceCount();
			if (selected->deviceIndex < 0 || selected->deviceIndex >= torchDeviceCount)
				selection = bridge::BackendSelection{bridge::Backend::CPU, 0, deviceUUID};
			else
				selection = *selected;
		}
		else if (selected)
		{
			selection = *selected;
		}
	}

	{
		std::lock_guard lock(m_cacheMutex);
		m_cache = SelectionCache{preference, deviceUUID, runtimeReady, selection};
	}
	return selection;
}

bool NeuralExecutor::IsAvailable(
	bridge::BackendPreference preference, const bridge::DeviceUUID& deviceUUID)
{
	try
	{
		if (!m_runtime.IsReady())
			return false;
		switch (preference)
		{
		case bridge::BackendPreference::CPU:
		case bridge::BackendPreference::Automatic:
			return true;
		case bridge::BackendPreference::CUDA:
			return ResolveBackend(bridge::BackendPreference::CUDA, deviceUUID).backend ==
			       bridge::Backend::CUDA;
		}
		return false;
	}
	catch (...)
	{
		return false;
	}
}

void NeuralExecutor::RunNeuralImage(const render::NeuralImageRequest& request)
{
	if (request.source.empty())
	{
		throw std::invalid_argument("NeuralPass: Python source is empty");
	}
	if (request.width == 0 || request.height == 0)
	{
		throw std::invalid_argument("NeuralPass: invalid image dimensions");
	}
	if (!m_runtime.IsReady())
	{
		throw std::runtime_error("NeuralPass: Python is not initialized");
	}

	const bridge::Backend backend = request.selection.backend;
	switch (backend)
	{
	case bridge::Backend::CPU:
		if (request.input.kind != bridge::ExternalMemoryKind::HostPointer ||
		    request.output.kind != bridge::ExternalMemoryKind::HostPointer)
		{
			throw std::invalid_argument(
				"NeuralPass: CPU execution requires host-pointer external memory");
		}
		break;
	case bridge::Backend::CUDA:
		if (request.input.kind != bridge::ExternalMemoryKind::OpaqueHandle ||
		    request.output.kind != bridge::ExternalMemoryKind::OpaqueHandle)
		{
			throw std::invalid_argument(
				"NeuralPass: CUDA execution requires opaque-handle external memory");
		}
		if (request.selection.deviceIndex < 0)
		{
			throw std::invalid_argument("NeuralPass: CUDA execution requires a device index");
		}
		break;
	default:
		throw std::invalid_argument("NeuralPass: unsupported execution backend");
	}
	if (request.input.nativeHandle == 0 || request.output.nativeHandle == 0 ||
	    request.input.allocationSize == 0 || request.output.allocationSize == 0)
	{
		throw std::invalid_argument("NeuralPass: external memory view is empty");
	}

	const bridge::BackendSelection& selection = request.selection;
	const bridge::TensorSpec tensorSpec{
		{static_cast<std::int64_t>(request.height), static_cast<std::int64_t>(request.width), 4},
		bridge::DType::Float16};
	std::string result;
	try
	{
		const bridge::ExternalTensor inputTensor =
			bridge::ImportExternalMemory(selection, request.input, tensorSpec);
		const bridge::ExternalTensor outputTensor =
			bridge::ImportExternalMemory(selection, request.output, tensorSpec);
		ExportedManagedTensor inputManaged(inputTensor.ExportDLPack());
		ExportedManagedTensor outputManaged(outputTensor.ExportDLPack());

		const std::string cameraViewProjHex = request.camera
			? MatrixHex(request.camera->viewProj) : std::string{};
		const std::string cameraViewHex = request.camera
			? MatrixHex(request.camera->view) : std::string{};
		const std::array<std::string, 7> args{
			std::string(request.source),
			std::string(bridge::BackendName(selection.backend)),
			std::to_string(selection.deviceIndex),
			std::to_string(request.width),
			std::to_string(request.height),
			cameraViewProjHex,
			cameraViewHex,
		};
		const std::array<script::PythonDLPackArgument, 2> dlpackArgs{{
			{inputManaged.Release(), DestroyManagedTensor},
			{outputManaged.Release(), DestroyManagedTensor},
		}};
		result = m_runtime.CallWithDLPack(kRuntimeModule, "run", args, dlpackArgs);
	}
	catch (const std::exception& error)
	{
		try
		{
			bridge::Synchronize(selection);
		}
		catch (const std::exception& syncError)
		{
			NEURUS_ERR("NeuralPass: backend synchronization failed: " << syncError.what());
		}
		throw std::runtime_error(std::string("NeuralPass: ") + error.what());
	}
	try
	{
		bridge::Synchronize(selection);
	}
	catch (const std::exception& error)
	{
		throw std::runtime_error(std::string("NeuralPass: ") + error.what());
	}
	if (!result.empty())
	{
		throw std::runtime_error("NeuralPass: unexpected runtime result '" + result + "'");
	}
}

render::NeuralPassExecutor NeuralExecutor::MakeHooks()
{
	render::NeuralPassExecutor hooks;
	hooks.resolveBackend = [this](bridge::BackendPreference preference,
	                              const bridge::DeviceUUID& deviceUUID)
	{
		return ResolveBackend(preference, deviceUUID);
	};
	hooks.isAvailable = [this](bridge::BackendPreference preference,
	                           const bridge::DeviceUUID& deviceUUID)
	{
		return IsAvailable(preference, deviceUUID);
	};
	hooks.run = [this](const render::NeuralImageRequest& request)
	{
		RunNeuralImage(request);
	};
	return hooks;
}

void NeuralExecutor::InvalidateBackendCache()
{
	std::lock_guard lock(m_cacheMutex);
	m_cache.reset();
	m_torchCUDACountCached = false;
	m_torchCUDADeviceCount = 0;
}

}  // namespace neurus::neural
