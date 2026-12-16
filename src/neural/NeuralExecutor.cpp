/**
 * @file NeuralExecutor.cpp
 * @brief Backend selection and neural image execution over the Python runtime.
 */

#include "neural/NeuralExecutor.hpp"

#include <array>
#include <charconv>
#include <cstdint>
#include <exception>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>

#include "core/Log.hpp"

namespace neurus::neural
{
namespace
{

constexpr const char* kRuntimeModule = "neurus.render.neural.runtime";

std::string UuidHex(const bridge::DeviceUuid& deviceUuid)
{
	static constexpr char kDigits[] = "0123456789abcdef";
	std::string text;
	text.reserve(deviceUuid.size() * 2);
	for (const std::uint8_t byte : deviceUuid)
	{
		text.push_back(kDigits[byte >> 4]);
		text.push_back(kDigits[byte & 0x0f]);
	}
	return text;
}

const char* MemoryKindName(bridge::ExternalMemoryKind kind)
{
	switch (kind)
	{
	case bridge::ExternalMemoryKind::OpaqueHandle: return "opaque";
	case bridge::ExternalMemoryKind::HostPointer: return "host";
	}
	throw std::invalid_argument("NeuralPass: unsupported external-memory kind");
}

}  // namespace

NeuralExecutor::NeuralExecutor(script::PythonRuntime& runtime)
	: m_runtime(runtime)
{
}

NeuralExecutor::~NeuralExecutor() = default;

int NeuralExecutor::TorchCudaDeviceCount()
{
	if (!m_runtime.IsReady())
		return 0;
	{
		std::lock_guard lock(m_cacheMutex);
		if (m_torchCudaCountCached)
			return m_torchCudaDeviceCount;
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
		m_torchCudaCountCached = true;
		m_torchCudaDeviceCount = count;
	}
	return count;
}

bridge::BackendSelection NeuralExecutor::ResolveBackend(
	bridge::BackendPreference preference, const bridge::DeviceUuid& deviceUuid)
{
	const bool runtimeReady = m_runtime.IsReady();
	{
		std::lock_guard lock(m_cacheMutex);
		if (m_cache && m_cache->preference == preference &&
		    m_cache->deviceUuid == deviceUuid && m_cache->runtimeReady == runtimeReady)
		{
			return m_cache->selection;
		}
	}

	bridge::BackendSelection selection{bridge::Backend::Cpu, -1, deviceUuid};
	if (runtimeReady)
	{
		const auto selected = bridge::SelectBackend(preference, deviceUuid);
		if (selected && selected->backend == bridge::Backend::Cuda)
		{
			const int torchDeviceCount = TorchCudaDeviceCount();
			if (selected->deviceIndex < 0 || selected->deviceIndex >= torchDeviceCount)
				selection = bridge::BackendSelection{bridge::Backend::Cpu, -1, deviceUuid};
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
		m_cache = SelectionCache{preference, deviceUuid, runtimeReady, selection};
	}
	return selection;
}

bool NeuralExecutor::IsAvailable(
	bridge::BackendPreference preference, const bridge::DeviceUuid& deviceUuid)
{
	try
	{
		if (!m_runtime.IsReady())
			return false;
		switch (preference)
		{
		case bridge::BackendPreference::Cpu:
		case bridge::BackendPreference::Automatic:
			return true;
		case bridge::BackendPreference::Cuda:
			return ResolveBackend(bridge::BackendPreference::Cuda, deviceUuid).backend ==
			       bridge::Backend::Cuda;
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
	case bridge::Backend::Cpu:
		if (request.input.kind != bridge::ExternalMemoryKind::HostPointer ||
		    request.output.kind != bridge::ExternalMemoryKind::HostPointer)
		{
			throw std::invalid_argument(
				"NeuralPass: CPU execution requires host-pointer external memory");
		}
		break;
	case bridge::Backend::Cuda:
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

	const std::array<std::string, 13> args{
		std::string(request.source),
		std::string(bridge::BackendName(request.selection.backend)),
		std::to_string(request.selection.deviceIndex),
		std::to_string(request.input.nativeHandle),
		MemoryKindName(request.input.kind),
		std::to_string(request.input.allocationSize),
		std::to_string(request.output.nativeHandle),
		MemoryKindName(request.output.kind),
		std::to_string(request.output.allocationSize),
		std::to_string(request.width),
		std::to_string(request.height),
		std::string(bridge::BackendPreferenceName(request.preference)),
		UuidHex(request.deviceUuid),
	};
	std::string result;
	try
	{
		result = m_runtime.Call(kRuntimeModule, "run", args);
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
	                              const bridge::DeviceUuid& deviceUuid)
	{
		return ResolveBackend(preference, deviceUuid);
	};
	hooks.isAvailable = [this](bridge::BackendPreference preference,
	                           const bridge::DeviceUuid& deviceUuid)
	{
		return IsAvailable(preference, deviceUuid);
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
	m_torchCudaCountCached = false;
	m_torchCudaDeviceCount = 0;
}

}  // namespace neurus::neural
