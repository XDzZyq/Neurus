#include "NeuralPass.hpp"

#include "render/Barrier.hpp"
#include "render/Image.hpp"
#include "render/buffers/StagingBuffer.hpp"

#include <cstring>
#include <stdexcept>
#include <utility>

namespace neurus {

NeuralPass::NeuralPass(const vk::raii::Device& device,
                       const vk::raii::PhysicalDevice& physicalDevice,
                       std::string source)
	: m_device(device), m_physicalDevice(physicalDevice), m_source(std::move(source))
{
}

NeuralPass::~NeuralPass() = default;

PassStats NeuralPass::Record(vk::CommandBuffer, const PassFrame&)
{
	throw std::logic_error("NeuralPass requires a split graph submission");
}

void NeuralPass::RecordRead(vk::CommandBuffer cmd, const PassFrame& frame)
{
	Image* input = frame.resources.Input("image");
	m_output = frame.resources.Output("outputImage");
	if (!input || !m_output)
		throw std::runtime_error("NeuralPass requires connected image and outputImage resources");
	if (input->Format() != vk::Format::eR16G16B16A16Sfloat ||
	    m_output->Format() != vk::Format::eR16G16B16A16Sfloat)
		throw std::runtime_error("NeuralPass requires RGBA16F input and output");
	if (input->Extent() != m_output->Extent())
		throw std::runtime_error("NeuralPass requires matching input and output extents");
	const auto extent = input->Extent();
	if (!m_readback || extent.width != m_width || extent.height != m_height)
	{
		m_width = extent.width;
		m_height = extent.height;
		const vk::DeviceSize size = static_cast<vk::DeviceSize>(m_width) * m_height * 8;
		m_readback = std::make_unique<StagingBuffer>(m_device, m_physicalDevice, size,
		    "NeuralPass::Readback", vk::BufferUsageFlagBits::eTransferDst);
		m_upload = std::make_unique<StagingBuffer>(m_device, m_physicalDevice, size,
		    "NeuralPass::Upload");
	}
	m_outputReady = false;
	Barrier::Transition(cmd, *input, ImageState::TransferSrc);
	Barrier::Transition(cmd, *m_readback, BufferState::TransferDst);
	vk::BufferImageCopy region({}, {}, {},
	    vk::ImageSubresourceLayers(vk::ImageAspectFlagBits::eColor, 0, 0, 1),
	    vk::Offset3D{}, vk::Extent3D(m_width, m_height, 1));
	cmd.copyImageToBuffer(*input->ImageHandle(), vk::ImageLayout::eTransferSrcOptimal,
	                      m_readback->buffer(), region);
	Barrier::Transition(cmd, *m_readback, BufferState::HostRead);
}

std::vector<uint8_t> NeuralPass::ReadbackBytes()
{
	if (!m_readback)
		throw std::logic_error("NeuralPass readback was not recorded");
	std::vector<uint8_t> bytes(static_cast<size_t>(m_readback->size()));
	void* mapped = m_readback->Map();
	std::memcpy(bytes.data(), mapped, bytes.size());
	m_readback->Unmap();
	return bytes;
}

void NeuralPass::StageOutput(const std::vector<uint8_t>& bytes)
{
	if (!m_upload || bytes.size() != m_upload->size())
		throw std::runtime_error("NeuralPass output byte count does not match RGBA16F extent");
	m_upload->Upload(bytes.data(), bytes.size());
	m_outputReady = true;
}

void NeuralPass::RecordWrite(vk::CommandBuffer cmd)
{
	if (!m_outputReady || !m_output)
		throw std::logic_error("NeuralPass has no staged output");
	Barrier::Transition(cmd, *m_upload, BufferState::TransferSrc);
	Barrier::Transition(cmd, *m_output, ImageState::TransferDst);
	vk::BufferImageCopy region({}, {}, {},
	    vk::ImageSubresourceLayers(vk::ImageAspectFlagBits::eColor, 0, 0, 1),
	    vk::Offset3D{}, vk::Extent3D(m_width, m_height, 1));
	cmd.copyBufferToImage(m_upload->buffer(), *m_output->ImageHandle(),
	                      vk::ImageLayout::eTransferDstOptimal, region);
	m_outputReady = false;
}

} // namespace neurus
