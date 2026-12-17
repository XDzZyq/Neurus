#include "NeuralPass.hpp"

#include "render/Barrier.hpp"
#include "render/Image.hpp"
#include "render/RenderCache.hpp"
#include "render/resources/CameraGPU.hpp"
#include "core/Log.hpp"

#include <cstddef>
#include <cstring>
#include <stdexcept>
#include <utility>

namespace neurus {

NeuralPass::NeuralPass(std::string source,
                       vk::ExternalMemoryHandleTypeFlagBits externalMemoryHandleType)
	: m_source(std::move(source))
	, m_externalMemoryHandleType(externalMemoryHandleType)
{
}

void NeuralPass::UseExternalMemory(const bool enabled)
{
	if (m_useExternalMemory == enabled)
		return;
	m_useExternalMemory = enabled;
	m_externalBuffersLogged = false;
	m_externalExecutionLogged = false;
}

PassStats NeuralPass::Record(vk::CommandBuffer, const PassFrame&)
{
	throw std::logic_error("NeuralPass requires a split graph submission");
}

void NeuralPass::ClearPendingState()
{
	m_outputImage = nullptr;
	m_pendingCache = nullptr;
	m_camera.reset();
	m_inputBuffer = {};
	m_outputBuffer = {};
	m_pendingSize = 0;
	m_outputReady = false;
}

void NeuralPass::Cancel()
{
	ClearPendingState();
}

void NeuralPass::RecordRead(vk::CommandBuffer cmd, const PassFrame& frame)
{
	ClearPendingState();
	try
	{
		Image* input = frame.resources.Input("image");
		Image* output = frame.resources.Output("outputImage");
		if (!input || !output)
			throw std::runtime_error("NeuralPass requires connected image and outputImage resources");
		if (input->Format() != vk::Format::eR16G16B16A16Sfloat ||
		    output->Format() != vk::Format::eR16G16B16A16Sfloat)
			throw std::runtime_error("NeuralPass requires RGBA16F input and output");
		if (input->Extent() != output->Extent())
			throw std::runtime_error("NeuralPass requires matching input and output extents");
		if (m_useExternalMemory && m_externalMemoryHandleType == vk::ExternalMemoryHandleTypeFlagBits{})
			throw std::runtime_error("NeuralPass external memory requires a handle type");

		const vk::Extent2D extent = input->Extent();
		const vk::DeviceSize size =
			static_cast<vk::DeviceSize>(extent.width) * extent.height * 8;
		if (size == 0)
			throw std::runtime_error("NeuralPass requires a non-empty image extent");

		if (frame.resources.InputBuffer("camera"))
		{
			const CameraGPU& camera = frame.cache.GetCameraGPU();
			if (!camera.IsValid())
				throw std::runtime_error("NeuralPass camera input is not initialized");
			const CameraUBOData& data = camera.GetData();
			render::NeuralCamera cameraData;
			std::memcpy(cameraData.viewProj.data(), &data.viewProj[0][0],
			            sizeof(cameraData.viewProj));
			std::memcpy(cameraData.view.data(), &data.view[0][0],
			            sizeof(cameraData.view));
			m_camera = cameraData;
		}

		m_width = extent.width;
		m_height = extent.height;
		m_pendingSize = size;

		const bool hostVisible = !m_useExternalMemory;
		const vk::ExternalMemoryHandleTypeFlagBits handleType =
			m_useExternalMemory ? m_externalMemoryHandleType : vk::ExternalMemoryHandleTypeFlagBits{};
		m_inputBuffer = frame.cache.AcquireExternalBuffer(
			kInputKey, size, hostVisible, handleType, kInputKey);
		m_outputBuffer = frame.cache.AcquireExternalBuffer(
			kOutputKey, size, hostVisible, handleType, kOutputKey);
		if (!m_inputBuffer || !m_outputBuffer ||
		    m_inputBuffer.size != m_pendingSize || m_outputBuffer.size != m_pendingSize)
			throw std::runtime_error("NeuralPass failed to acquire matching external buffers");

		m_pendingCache = &frame.cache;
		m_outputImage = output;
		m_outputReady = false;

		if (m_useExternalMemory && (!m_externalBuffersLogged || m_loggedExternalSize != size))
		{
			NEURUS_LOG("[NeuralPass] shared GPU buffers " << m_width << "x" << m_height);
			m_loggedExternalSize = size;
			m_externalBuffersLogged = true;
		}

		Barrier::Transition(cmd, *input, ImageState::TransferSrc);
		Barrier::Transition(cmd, *m_inputBuffer.buffer, BufferState::TransferDst);
		const vk::BufferImageCopy region({}, {}, {},
			vk::ImageSubresourceLayers(vk::ImageAspectFlagBits::eColor, 0, 0, 1),
			vk::Offset3D{}, vk::Extent3D(m_width, m_height, 1));
		cmd.copyImageToBuffer(*input->ImageHandle(), vk::ImageLayout::eTransferSrcOptimal,
		                      m_inputBuffer.buffer->buffer(), region);
		// CPU reads the mapped host buffer after the timeline wait. Device
		// external buffers stay TransferDst for the accelerator consumer.
		if (!m_useExternalMemory)
			Barrier::Transition(cmd, *m_inputBuffer.buffer, BufferState::HostRead);
	}
	catch (...)
	{
		ClearPendingState();
		throw;
	}
}

bridge::ExternalMemoryView NeuralPass::InputView() const
{
	if (!m_inputBuffer.buffer)
		throw std::logic_error("NeuralPass input buffer has not been recorded");
	return m_inputBuffer.view;
}

bridge::ExternalMemoryView NeuralPass::OutputView() const
{
	if (!m_outputBuffer.buffer)
		throw std::logic_error("NeuralPass output buffer has not been recorded");
	return m_outputBuffer.view;
}

void NeuralPass::MarkOutputReady()
{
	if (!m_outputBuffer.buffer || !m_outputImage)
		throw std::logic_error("NeuralPass has no recorded output buffer");
	if (m_outputBuffer.hostVisible)
	{
		// An accelerator or the CPU pass-through wrote the mapped host memory;
		// restore HostWrite so RecordWrite's TransferSrc barrier sources
		// Host/HostWrite instead of the previous frame's TransferSrc.
		m_outputBuffer.buffer->MarkHostWrite();
	}
	m_outputReady = true;
	if (m_useExternalMemory && !m_externalExecutionLogged)
	{
		NEURUS_LOG("[NeuralPass] inference completed on shared GPU memory");
		m_externalExecutionLogged = true;
	}
}

void NeuralPass::PassThroughInput()
{
	try
	{
		if (!m_inputBuffer.buffer || !m_outputBuffer.buffer || !m_outputImage)
			throw std::logic_error("NeuralPass pass-through requires recorded buffers");
		if (!m_inputBuffer.hostVisible || !m_outputBuffer.hostVisible)
			throw std::logic_error("NeuralPass pass-through requires host-visible buffers");
		if (m_pendingSize == 0 ||
		    m_inputBuffer.size != m_pendingSize ||
		    m_outputBuffer.size != m_pendingSize)
			throw std::runtime_error("NeuralPass pass-through buffer size mismatch");

		void* inputData = m_inputBuffer.buffer->Map();
		void* outputData = m_outputBuffer.buffer->Map();
		std::memcpy(outputData, inputData, static_cast<std::size_t>(m_pendingSize));
		m_inputBuffer.buffer->Unmap();
		m_outputBuffer.buffer->Unmap();
		// MarkOutputReady() restores HostWrite on the host-visible output so the
		// following TransferSrc barrier sources Host/HostWrite.
		MarkOutputReady();
	}
	catch (...)
	{
		ClearPendingState();
		throw;
	}
}

void NeuralPass::RecordWrite(vk::CommandBuffer cmd)
{
	try
	{
		if (!m_outputReady || !m_outputImage || !m_pendingCache || !m_outputBuffer.buffer)
			throw std::logic_error("NeuralPass has no staged output");
		if (!m_pendingCache->IsExternalBufferCurrent(kOutputKey, m_outputBuffer.generation))
			throw std::runtime_error("NeuralPass output buffer changed between RecordRead and RecordWrite");

		const RenderCache::ExternalBufferLease current =
			m_pendingCache->FindExternalBuffer(kOutputKey);
		if (!current ||
		    current.generation != m_outputBuffer.generation ||
		    current.buffer != m_outputBuffer.buffer ||
		    current.size != m_pendingSize)
			throw std::runtime_error("NeuralPass output buffer changed between RecordRead and RecordWrite");

		// Host path: MarkOutputReady()/PassThroughInput() left HostWrite as the
		// source state. Device path keeps the state tracked by prior frames.
		Barrier::Transition(cmd, *current.buffer, BufferState::TransferSrc);
		Barrier::Transition(cmd, *m_outputImage, ImageState::TransferDst);
		const vk::BufferImageCopy region({}, {}, {},
			vk::ImageSubresourceLayers(vk::ImageAspectFlagBits::eColor, 0, 0, 1),
			vk::Offset3D{}, vk::Extent3D(m_width, m_height, 1));
		cmd.copyBufferToImage(current.buffer->buffer(), *m_outputImage->ImageHandle(),
		                      vk::ImageLayout::eTransferDstOptimal, region);
		ClearPendingState();
	}
	catch (...)
	{
		ClearPendingState();
		throw;
	}
}

} // namespace neurus
