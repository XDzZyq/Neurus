#include "NeuralPass.hpp"

#include "render/Image.hpp"
#include "render/RenderCache.hpp"
#include "render/resources/ShaderGPU.hpp"
#include "core/Log.hpp"

#include <cstddef>
#include <cstring>
#include <stdexcept>
#include <utility>

namespace neurus {

NeuralPass::NeuralPass(std::shared_ptr<const ShaderGPU> shader,
                       vk::ExternalMemoryHandleTypeFlagBits externalMemoryHandleType,
                       std::string keyPrefix)
	: m_shader(std::move(shader))
	, m_externalMemoryHandleType(externalMemoryHandleType)
	, m_inputKey(keyPrefix + "::Input")
	, m_outputKey(keyPrefix + "::Output")
{
	if (!m_shader)
		throw std::invalid_argument("NeuralPass requires an uploaded neural shader");
}

const std::string& NeuralPass::Source() const
{
	return m_shader->GetStage(ShaderType::NEURAL).code;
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
	throw std::logic_error("NeuralPass executes through RenderGraph::Execute");
}

void NeuralPass::ClearPendingState()
{
	m_inputImage = nullptr;
	m_outputImage = nullptr;
	m_inputBuffer = {};
	m_outputBuffer = {};
	m_pendingSize = 0;
	m_outputReady = false;
}

void NeuralPass::Cancel()
{
	ClearPendingState();
}

void NeuralPass::PrepareGraphFrame(const PassFrame& frame)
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

		m_width = extent.width;
		m_height = extent.height;
		m_pendingSize = size;

		const bool hostVisible = !m_useExternalMemory;
		const vk::ExternalMemoryHandleTypeFlagBits handleType =
			m_useExternalMemory ? m_externalMemoryHandleType : vk::ExternalMemoryHandleTypeFlagBits{};
		m_inputBuffer = frame.cache.AcquireExternalBuffer(
			m_inputKey, size, hostVisible, handleType, m_inputKey.c_str());
		m_outputBuffer = frame.cache.AcquireExternalBuffer(
			m_outputKey, size, hostVisible, handleType, m_outputKey.c_str());
		if (!m_inputBuffer || !m_outputBuffer ||
		    m_inputBuffer.size != m_pendingSize || m_outputBuffer.size != m_pendingSize)
			throw std::runtime_error("NeuralPass failed to acquire matching external buffers");

		const RenderCache::ExternalBufferLease currentOutput =
			frame.cache.FindExternalBuffer(m_outputKey);
		if (!frame.cache.IsExternalBufferCurrent(m_outputKey, m_outputBuffer.generation) ||
		    !currentOutput ||
		    currentOutput.generation != m_outputBuffer.generation ||
		    currentOutput.buffer != m_outputBuffer.buffer ||
		    currentOutput.size != m_pendingSize)
			throw std::runtime_error("NeuralPass output buffer changed while preparing frame");

		m_inputImage = input;
		m_outputImage = output;
		m_outputReady = false;

		if (m_useExternalMemory && (!m_externalBuffersLogged || m_loggedExternalSize != size))
		{
			NEURUS_LOG("[NeuralPass] shared GPU buffers " << m_width << "x" << m_height);
			m_loggedExternalSize = size;
			m_externalBuffersLogged = true;
		}
	}
	catch (...)
	{
		ClearPendingState();
		throw;
	}
}

std::vector<GraphPortAccessOverride> NeuralPass::GraphPortAccessOverrides() const
{
	return {
		{"image", GraphImageUsage::TransferRead, GraphAccessPhase::NeuralRead, std::nullopt},
		{"outputImage", GraphImageUsage::TransferWrite, GraphAccessPhase::NeuralWrite, std::nullopt},
	};
}

void NeuralPass::CollectGraphAccesses(const PassFrame& frame,
                                      std::vector<GraphImageAccess>& images,
                                      std::vector<GraphBufferAccess>& buffers) const
{
	(void)images;
	(void)frame;
	if (!m_inputBuffer.buffer || !m_outputBuffer.buffer)
		throw std::logic_error("NeuralPass::CollectGraphAccesses called before PrepareGraphFrame");

	GraphBufferAccess inputWrite;
	inputWrite.buffer = m_inputBuffer.buffer;
	inputWrite.usage = GraphBufferUsage::TransferWrite;
	inputWrite.phase = GraphAccessPhase::NeuralRead;
	inputWrite.timing = GraphAccessTiming::Before;
	buffers.push_back(inputWrite);

	if (m_inputBuffer.view.kind == bridge::ExternalMemoryKind::HostPointer)
	{
		GraphBufferAccess inputHostRead;
		inputHostRead.buffer = m_inputBuffer.buffer;
		inputHostRead.usage = GraphBufferUsage::HostRead;
		inputHostRead.phase = GraphAccessPhase::NeuralRead;
		inputHostRead.timing = GraphAccessTiming::After;
		buffers.push_back(inputHostRead);
	}

	GraphBufferAccess outputExternalWrite;
	outputExternalWrite.buffer = m_outputBuffer.buffer;
	outputExternalWrite.usage = m_outputBuffer.hostVisible
		? GraphBufferUsage::HostWrite
		: GraphBufferUsage::ExternalWrite;
	outputExternalWrite.phase = GraphAccessPhase::NeuralWrite;
	outputExternalWrite.timing = GraphAccessTiming::Before;
	buffers.push_back(outputExternalWrite);

	GraphBufferAccess outputTransferRead;
	outputTransferRead.buffer = m_outputBuffer.buffer;
	outputTransferRead.usage = GraphBufferUsage::TransferRead;
	outputTransferRead.phase = GraphAccessPhase::NeuralWrite;
	outputTransferRead.timing = GraphAccessTiming::Before;
	buffers.push_back(outputTransferRead);
}

void NeuralPass::RecordRead(vk::CommandBuffer cmd)
{
	try
	{
		if (!m_inputImage || !m_inputBuffer.buffer || m_pendingSize == 0)
			throw std::logic_error("NeuralPass::RecordRead called before PrepareGraphFrame");

		const vk::BufferImageCopy region({}, {}, {},
			vk::ImageSubresourceLayers(vk::ImageAspectFlagBits::eColor, 0, 0, 1),
			vk::Offset3D{}, vk::Extent3D(m_width, m_height, 1));
		cmd.copyImageToBuffer(*m_inputImage->ImageHandle(), vk::ImageLayout::eTransferSrcOptimal,
		                      m_inputBuffer.buffer->buffer(), region);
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
		throw std::logic_error("NeuralPass input buffer has not been prepared");
	return m_inputBuffer.view;
}

bridge::ExternalMemoryView NeuralPass::OutputView() const
{
	if (!m_outputBuffer.buffer)
		throw std::logic_error("NeuralPass output buffer has not been prepared");
	return m_outputBuffer.view;
}

void NeuralPass::MarkOutputReady()
{
	if (!m_outputBuffer.buffer || !m_outputImage)
		throw std::logic_error("NeuralPass has no prepared output buffer");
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
		if (!m_inputBuffer.buffer || !m_outputBuffer.buffer || !m_outputImage || !m_inputImage)
			throw std::logic_error("NeuralPass pass-through requires prepared buffers");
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
		if (!m_outputReady || !m_outputImage || !m_outputBuffer.buffer)
			throw std::logic_error("NeuralPass has no staged output");

		const vk::BufferImageCopy region({}, {}, {},
			vk::ImageSubresourceLayers(vk::ImageAspectFlagBits::eColor, 0, 0, 1),
			vk::Offset3D{}, vk::Extent3D(m_width, m_height, 1));
		cmd.copyBufferToImage(m_outputBuffer.buffer->buffer(), *m_outputImage->ImageHandle(),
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
