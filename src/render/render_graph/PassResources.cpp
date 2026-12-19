/**
 * @file PassResources.cpp
 * @brief Port-name image resolution for one node execution.
 */

#include "render_graph/PassResources.hpp"

#include <utility>

namespace neurus {

void PassResources::SetInput(std::string name, Image* image)
{
	m_inputs.insert_or_assign(std::move(name), image);
}

void PassResources::SetOutput(std::string name, Image* image)
{
	m_outputs.insert_or_assign(std::move(name), image);
}

void PassResources::SetInputBuffer(const std::string_view name,
                                   const vk::DescriptorBufferInfo descriptor,
                                   Buffer* tracked,
                                   const std::optional<bridge::ExternalMemoryView> externalView,
                                   const std::uint64_t externalGeneration)
{
	std::string key(name);
	m_inputBuffers.insert_or_assign(key, descriptor);
	m_inputBufferResources.insert_or_assign(key, tracked);
	m_inputBufferExternalViews.insert_or_assign(key, externalView);
	m_inputBufferExternalGenerations.insert_or_assign(std::move(key), externalGeneration);
}

void PassResources::SetInputImageDescriptor(std::string name, vk::DescriptorImageInfo info,
                                            vk::DescriptorType type)
{
	m_inputImageDescriptors.insert_or_assign(std::move(name),
	                                         DataInputImageDescriptor{info, type});
}

const vk::DescriptorBufferInfo* PassResources::InputBuffer(const std::string_view port) const
{
	const auto it = m_inputBuffers.find(std::string(port));
	return it == m_inputBuffers.end() ? nullptr : &it->second;
}

const DataInputImageDescriptor* PassResources::InputImageDescriptor(
	const std::string_view port) const
{
	const auto it = m_inputImageDescriptors.find(std::string(port));
	return it == m_inputImageDescriptors.end() ? nullptr : &it->second;
}

const Buffer* PassResources::InputBufferResource(const std::string_view port) const
{
	const auto it = m_inputBufferResources.find(std::string(port));
	return it == m_inputBufferResources.end() ? nullptr : it->second;
}

std::optional<bridge::ExternalMemoryView> PassResources::InputBufferExternalView(
	const std::string_view port) const
{
	const auto it = m_inputBufferExternalViews.find(std::string(port));
	return it == m_inputBufferExternalViews.end() ? std::nullopt : it->second;
}

std::uint64_t PassResources::InputBufferExternalGeneration(const std::string_view port) const
{
	const auto it = m_inputBufferExternalGenerations.find(std::string(port));
	return it == m_inputBufferExternalGenerations.end() ? 0 : it->second;
}

Image* PassResources::Input(const std::string_view port) const
{
	const auto it = m_inputs.find(std::string(port));
	return it == m_inputs.end() ? nullptr : it->second;
}

Image* PassResources::Output(const std::string_view port) const
{
	const auto it = m_outputs.find(std::string(port));
	return it == m_outputs.end() ? nullptr : it->second;
}

} // namespace neurus
