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
                                   Buffer* tracked)
{
	std::string key(name);
	m_inputBuffers.insert_or_assign(key, descriptor);
	m_inputBufferResources.insert_or_assign(key, tracked);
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
