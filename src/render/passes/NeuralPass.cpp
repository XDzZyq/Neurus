#include "NeuralPass.hpp"

#include "render/Barrier.hpp"
#include "render/Image.hpp"
#include "render/buffers/StagingBuffer.hpp"
#include "render/buffers/ExternalBuffer.hpp"
#include "core/Log.hpp"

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
	if (extent.width != m_width || extent.height != m_height ||
	    (m_useCuda ? (!m_cudaInput || !m_cudaOutput) : (!m_readback || !m_upload)))
	{
		m_width = extent.width;
		m_height = extent.height;
		const vk::DeviceSize size = static_cast<vk::DeviceSize>(m_width) * m_height * 8;
		if (m_useCuda)
		{
			m_cudaInput = std::make_unique<ExternalBuffer>(m_device, m_physicalDevice, size,
			    "NeuralPass::CudaInput");
			m_cudaOutput = std::make_unique<ExternalBuffer>(m_device, m_physicalDevice, size,
			    "NeuralPass::CudaOutput");
			NEURUS_LOG("[NeuralPass] CUDA shared GPU buffers " << m_width << "x" << m_height);
		}
		else
		{
			m_readback = std::make_unique<StagingBuffer>(m_device, m_physicalDevice, size,
			    "NeuralPass::Readback", vk::BufferUsageFlagBits::eTransferDst);
			m_upload = std::make_unique<StagingBuffer>(m_device, m_physicalDevice, size,
			    "NeuralPass::Upload");
		}
	}
	m_outputReady = false;
	Barrier::Transition(cmd, *input, ImageState::TransferSrc);
	Buffer& readBuffer = m_useCuda ? static_cast<Buffer&>(*m_cudaInput) : static_cast<Buffer&>(*m_readback);
	Barrier::Transition(cmd, readBuffer, BufferState::TransferDst);
	vk::BufferImageCopy region({}, {}, {},
	    vk::ImageSubresourceLayers(vk::ImageAspectFlagBits::eColor, 0, 0, 1),
	    vk::Offset3D{}, vk::Extent3D(m_width, m_height, 1));
	cmd.copyImageToBuffer(*input->ImageHandle(), vk::ImageLayout::eTransferSrcOptimal,
	                      readBuffer.buffer(), region);
	if (!m_useCuda)
		Barrier::Transition(cmd, readBuffer, BufferState::HostRead);
}

std::uint64_t NeuralPass::InputHandle() const { return m_cudaInput->ExportHandle(); }
std::uint64_t NeuralPass::OutputHandle() const { return m_cudaOutput->ExportHandle(); }
std::uint64_t NeuralPass::InputAllocationSize() const { return m_cudaInput->AllocationSize(); }
std::uint64_t NeuralPass::OutputAllocationSize() const { return m_cudaOutput->AllocationSize(); }
void NeuralPass::StageCudaOutput()
{
	m_outputReady = true;
	if (!m_cudaExecutionLogged)
	{
		NEURUS_LOG("[NeuralPass] CUDA inference completed on shared GPU memory");
		m_cudaExecutionLogged = true;
	}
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
	Buffer& uploadBuffer = m_useCuda
		? static_cast<Buffer&>(*m_cudaOutput)
		: static_cast<Buffer&>(*m_upload);
	Barrier::Transition(cmd, uploadBuffer, BufferState::TransferSrc);
	Barrier::Transition(cmd, *m_output, ImageState::TransferDst);
	vk::BufferImageCopy region({}, {}, {},
	    vk::ImageSubresourceLayers(vk::ImageAspectFlagBits::eColor, 0, 0, 1),
	    vk::Offset3D{}, vk::Extent3D(m_width, m_height, 1));
	cmd.copyBufferToImage(uploadBuffer.buffer(), *m_output->ImageHandle(),
	                      vk::ImageLayout::eTransferDstOptimal, region);
	m_outputReady = false;
}

} // namespace neurus
