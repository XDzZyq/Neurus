/**
 * @file NeuralExecutor.cpp
 * @brief Backend selection and neural pass execution over the Python runtime.
 */

#include "neural/NeuralExecutor.hpp"

#include <nlohmann/json.hpp>

#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <stdexcept>
#include <string>
#include <system_error>
#include <unordered_set>
#include <utility>
#include <vector>

#include "core/Log.hpp"
#include "neurus_bridge/Import.hpp"
#include "neurus_bridge/TensorBuffer.hpp"

namespace neurus::neural
{
namespace
{

constexpr const char* kRuntimeModule = "neurus.render.neural.runtime";

void DestroyManagedTensor(void* tensor)
{
	auto* managed = static_cast<DLManagedTensor*>(tensor);
	managed->deleter(managed);
}

/// @brief Temporarily owns an exported DLPack tensor until PythonRuntime takes it.
class ExportedManagedTensor
{
public:
	ExportedManagedTensor() = default;
	explicit ExportedManagedTensor(DLManagedTensor* tensor) : m_tensor(tensor) {}
	~ExportedManagedTensor()
	{
		if (m_tensor)
			m_tensor->deleter(m_tensor);
	}

	ExportedManagedTensor(const ExportedManagedTensor&) = delete;
	ExportedManagedTensor& operator=(const ExportedManagedTensor&) = delete;
	ExportedManagedTensor(ExportedManagedTensor&& other) noexcept
		: m_tensor(std::exchange(other.m_tensor, nullptr))
	{
	}
	ExportedManagedTensor& operator=(ExportedManagedTensor&& other) noexcept
	{
		if (this != &other)
		{
			if (m_tensor)
				m_tensor->deleter(m_tensor);
			m_tensor = std::exchange(other.m_tensor, nullptr);
		}
		return *this;
	}

	DLManagedTensor* Release()
	{
		return std::exchange(m_tensor, nullptr);
	}

private:
	DLManagedTensor* m_tensor = nullptr;
};

const char* BindingKindName(render::NeuralBindingKind kind)
{
	switch (kind)
	{
	case render::NeuralBindingKind::Image:
		return "image";
	case render::NeuralBindingKind::Camera:
		return "camera";
	case render::NeuralBindingKind::Buffer:
		return "buffer";
	}
	throw std::invalid_argument("NeuralPass: unsupported input binding kind");
}

void ValidateTensorSpec(const char* role,
                        const std::string_view name,
                        const bridge::TensorSpec& tensor)
{
	std::size_t bytes = 0;
	try
	{
		bytes = tensor.ByteSize();
	}
	catch (const std::exception& error)
	{
		throw std::invalid_argument(std::string("NeuralPass: ") + role + " port '"
		                            + std::string(name) + "' has an invalid tensor spec: "
		                            + error.what());
	}
	if (bytes == 0)
	{
		throw std::invalid_argument(std::string("NeuralPass: ") + role + " port '"
		                            + std::string(name) + "' has a zero-size tensor spec");
	}
}

bool SameSelection(const bridge::BackendSelection& lhs,
                   const bridge::BackendSelection& rhs)
{
	return lhs.backend == rhs.backend &&
	       lhs.deviceIndex == rhs.deviceIndex &&
	       lhs.deviceUUID == rhs.deviceUUID;
}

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
		if (m_cache && !m_previousSelection)
			m_previousSelection = m_cache->selection;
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

void NeuralExecutor::RunNeuralPass(const render::NeuralPassRequest& request)
{
	if (request.source.empty())
	{
		throw std::invalid_argument("NeuralPass: Python source is empty");
	}
	if (!m_runtime.IsReady())
	{
		throw std::runtime_error("NeuralPass: Python is not initialized");
	}

	const bridge::BackendSelection& selection = request.selection;
	switch (selection.backend)
	{
	case bridge::Backend::CPU:
		break;
	case bridge::Backend::CUDA:
		if (selection.deviceIndex < 0)
		{
			throw std::invalid_argument("NeuralPass: CUDA execution requires a device index");
		}
		break;
	default:
		throw std::invalid_argument("NeuralPass: unsupported execution backend");
	}

	std::unordered_set<std::string_view> inputNames;
	for (const auto& input : request.inputs)
	{
		if (input.name.empty())
		{
			throw std::invalid_argument("NeuralPass: input port name is empty");
		}
		if (!inputNames.insert(input.name).second)
		{
			throw std::invalid_argument("NeuralPass: duplicate input port name '" +
			                            std::string(input.name) + "'");
		}
		switch (input.kind)
		{
		case render::NeuralBindingKind::Image:
		case render::NeuralBindingKind::Buffer:
			if (input.modelDType.empty())
			{
				throw std::invalid_argument("NeuralPass: input port '" +
				                            std::string(input.name) +
				                            "' requires a model dtype");
			}
			ValidateTensorSpec("input", input.name, input.tensor);
			break;
		case render::NeuralBindingKind::Camera:
			break;
		default:
			throw std::invalid_argument("NeuralPass: unsupported input binding kind");
		}
	}

	std::unordered_set<std::string_view> outputNames;
	for (const auto& output : request.outputs)
	{
		if (output.name.empty())
		{
			throw std::invalid_argument("NeuralPass: output port name is empty");
		}
		if (!outputNames.insert(output.name).second)
		{
			throw std::invalid_argument("NeuralPass: duplicate output port name '" +
			                            std::string(output.name) + "'");
		}
		if (output.modelDType.empty())
		{
			throw std::invalid_argument("NeuralPass: output port '" +
			                            std::string(output.name) +
			                            "' requires a model dtype");
		}
		ValidateTensorSpec("output", output.name, output.tensor);
	}

	nlohmann::json layout;
	layout["inputs"] = nlohmann::json::array();
	for (const auto& input : request.inputs)
	{
		nlohmann::json entry{
			{"name", std::string(input.name)},
			{"kind", BindingKindName(input.kind)},
		};
		if (input.kind != render::NeuralBindingKind::Camera || !input.modelDType.empty())
		{
			entry["model_dtype"] = std::string(input.modelDType);
		}
		layout["inputs"].push_back(std::move(entry));
	}
	layout["outputs"] = nlohmann::json::array();
	for (const auto& output : request.outputs)
	{
		layout["outputs"].push_back(nlohmann::json{
			{"name", std::string(output.name)},
			{"model_dtype", std::string(output.modelDType)},
			{"storage_dtype", std::string(bridge::DTypeName(output.tensor.dtype))},
		});
	}

	std::vector<bridge::ExternalTensor> imports;
	imports.reserve(request.inputs.size() + request.outputs.size());
	std::vector<bridge::TensorBuffer> cameraBuffers;
	cameraBuffers.reserve(request.inputs.size());
	std::vector<ExportedManagedTensor> managedTensors;
	managedTensors.reserve(request.inputs.size() + request.outputs.size());
	std::vector<script::PythonDLPackArgument> dlpackArgs;
	dlpackArgs.reserve(request.inputs.size() + request.outputs.size());
	std::array<std::string, 4> args;
	std::string result;
	try
	{
		for (const auto& input : request.inputs)
		{
			if (input.kind == render::NeuralBindingKind::Camera)
			{
				cameraBuffers.emplace_back(
					bridge::TensorSpec{{2, 4, 4}, bridge::DType::Float32});
				auto* data = static_cast<float*>(cameraBuffers.back().Data());
				std::memcpy(data, input.camera.viewProj.data(),
				            sizeof(input.camera.viewProj));
				std::memcpy(data + 16, input.camera.view.data(),
				            sizeof(input.camera.view));
				managedTensors.emplace_back(cameraBuffers.back().ExportDLPack());
			}
			else
			{
				imports.push_back(
					bridge::ImportExternalMemory(selection, input.view, input.tensor));
				managedTensors.emplace_back(imports.back().ExportDLPack());
			}
		}
		for (const auto& output : request.outputs)
		{
			imports.push_back(
				bridge::ImportExternalMemory(selection, output.view, output.tensor));
			managedTensors.emplace_back(imports.back().ExportDLPack());
		}
		for (auto& managed : managedTensors)
		{
			dlpackArgs.push_back({managed.Release(), DestroyManagedTensor});
		}

		args = {
			std::string(request.source),
			std::string(bridge::BackendName(selection.backend)),
			std::to_string(selection.deviceIndex),
			layout.dump(),
		};
		result = m_runtime.CallWithDLPack(kRuntimeModule, "run", args, dlpackArgs);
	}
	catch (const std::invalid_argument& error)
	{
		try
		{
			bridge::Synchronize(selection);
		}
		catch (const std::exception& syncError)
		{
			NEURUS_ERR("NeuralPass: backend synchronization failed: " << syncError.what());
		}
		throw std::invalid_argument(std::string("NeuralPass: ") + error.what());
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

void NeuralExecutor::Synchronize()
{
	std::optional<bridge::BackendSelection> previous;
	bridge::BackendSelection selection{bridge::Backend::CPU, 0, {}};
	{
		std::lock_guard lock(m_cacheMutex);
		previous = m_previousSelection;
		if (m_cache)
			selection = m_cache->selection;
	}
	if (previous)
	{
		bridge::Synchronize(*previous);
		if (!SameSelection(*previous, selection))
		{
			// The cached selection differs from the still-active previous one: it
			// is a rejected candidate that was never committed. Keep the active
			// marker until the renderer commits or reverts the candidate, and
			// never synchronize or clear the pool based on the rejected candidate.
			return;
		}
		{
			std::lock_guard lock(m_cacheMutex);
			if (m_previousSelection && SameSelection(*m_previousSelection, *previous))
				m_previousSelection.reset();
		}
		return;
	}
	bridge::Synchronize(selection);
}

void NeuralExecutor::SynchronizePreviousSelection()
{
	std::optional<bridge::BackendSelection> previous;
	{
		std::lock_guard lock(m_cacheMutex);
		previous = m_previousSelection;
	}
	if (!previous)
		return;
	bridge::Synchronize(*previous);
	{
		std::lock_guard lock(m_cacheMutex);
		if (m_previousSelection && SameSelection(*m_previousSelection, *previous))
			m_previousSelection.reset();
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
	hooks.run = [this](const render::NeuralPassRequest& request)
	{
		RunNeuralPass(request);
	};
	hooks.synchronize = [this] { Synchronize(); };
	hooks.synchronizePrevious = [this] { SynchronizePreviousSelection(); };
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
