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

std::optional<std::string> NeuralExecutor::ProbeBackend(
	bridge::BackendPreference preference, const bridge::DeviceUuid& deviceUuid)
{
	try
	{
		const bool runtimeReady = m_runtime.IsReady();
		{
			std::lock_guard lock(m_cacheMutex);
			if (m_cache && m_cache->preference == preference &&
			    m_cache->deviceUuid == deviceUuid && m_cache->runtimeReady == runtimeReady)
			{
				return m_cache->probe;
			}
			if (!runtimeReady)
			{
				m_cache.reset();
				return std::string{};
			}
		}

		const std::array<std::string, 2> args{
			std::string(bridge::BackendPreferenceName(preference)),
			UuidHex(deviceUuid),
		};
		std::string probe = m_runtime.Call(kRuntimeModule, "select_backend", args);
		{
			std::lock_guard lock(m_cacheMutex);
			m_cache = SelectionCache{preference, deviceUuid, runtimeReady, probe};
		}
		return probe;
	}
	catch (const std::exception& error)
	{
		NEURUS_ERR("NeuralExecutor: backend selection failed: " << error.what());
		return std::nullopt;
	}
}

bridge::BackendSelection NeuralExecutor::ParseSelection(
	const std::string& probe, const bridge::DeviceUuid& deviceUuid) const
{
	bridge::BackendSelection fallback{bridge::Backend::Cpu, -1, deviceUuid};
	if (probe.starts_with("cuda:"))
	{
		const std::string_view indexText = std::string_view(probe).substr(5);
		int deviceIndex = 0;
		const auto [end, error] = std::from_chars(
			indexText.data(), indexText.data() + indexText.size(), deviceIndex);
		if (error == std::errc{} && end == indexText.data() + indexText.size() &&
		    deviceIndex >= 0)
		{
			return bridge::BackendSelection{bridge::Backend::Cuda, deviceIndex, deviceUuid};
		}
		NEURUS_ERR("NeuralExecutor: malformed backend selection '" << probe
		                                                           << "'; falling back to CPU");
		return fallback;
	}
	if (probe == "cpu" || probe.empty())
	{
		return fallback;
	}
	NEURUS_ERR("NeuralExecutor: unknown backend selection '" << probe << "'; falling back to CPU");
	return fallback;
}

bridge::BackendSelection NeuralExecutor::ResolveBackend(
	bridge::BackendPreference preference, const bridge::DeviceUuid& deviceUuid)
{
	const std::optional<std::string> probe = ProbeBackend(preference, deviceUuid);
	if (!probe)
	{
		return bridge::BackendSelection{bridge::Backend::Cpu, -1, deviceUuid};
	}
	return ParseSelection(*probe, deviceUuid);
}

bool NeuralExecutor::IsAvailable(
	bridge::BackendPreference preference, const bridge::DeviceUuid& deviceUuid)
{
	try
	{
		const std::optional<std::string> probe = ProbeBackend(preference, deviceUuid);
		if (!probe)
		{
			return false;
		}
		const std::string& result = *probe;
		switch (preference)
		{
		case bridge::BackendPreference::Cpu:
			return result == "cpu";
		case bridge::BackendPreference::Cuda:
			return result.starts_with("cuda:");
		case bridge::BackendPreference::Automatic:
			return !result.empty();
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
}

}  // namespace neurus::neural
