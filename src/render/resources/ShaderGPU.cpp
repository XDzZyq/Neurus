/**
 * @file ShaderGPU.cpp
 * @brief Shader module construction from uploaded stage bytecode or neural source.
 */

#include "render/resources/ShaderGPU.hpp"

#include <stdexcept>

namespace neurus
{

ShaderGPU::ShaderGPU(const vk::raii::Device& device, const render::UploadShaderRequest& request)
	: m_id(request.shaderId)
	, m_version(request.version)
	, m_type(request.primaryType)
	, m_stages(request.stages)
{
	if (m_type == ShaderType::NEURAL)
	{
		const auto neural = m_stages.find(ShaderType::NEURAL);
		if (neural == m_stages.end() || neural->second.code.empty())
		{
			throw std::invalid_argument("Neural shader upload has no compiled Python source");
		}
		m_neuralManifest = neural->second.neuralManifest;
		// Neural programs execute from source; no Vulkan module is created.
		return;
	}
	for (const auto& [stage, data] : m_stages)
	{
		if (data.spv.empty())
		{
			throw std::invalid_argument("Shader upload has an empty stage");
		}
		m_modules.emplace(stage, vk::raii::ShaderModule(device, vk::ShaderModuleCreateInfo({}, data.spv)));
	}
}

const render::ShaderStageUpload* ShaderGPU::FindStage(const ShaderType stage) const
{
	const auto found = m_stages.find(stage);
	return found == m_stages.end() ? nullptr : &found->second;
}

} // namespace neurus
