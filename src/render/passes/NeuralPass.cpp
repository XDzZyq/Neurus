#include "NeuralPass.hpp"

#include "render/Image.hpp"
#include "render/RenderCache.hpp"
#include "render/render_graph/ResourceTag.hpp"
#include "render/resources/ShaderGPU.hpp"
#include "core/Log.hpp"

#include <cstddef>
#include <stdexcept>
#include <utility>

namespace neurus {

namespace {

const char* PortRole(const bool output)
{
	return output ? "output" : "input";
}

vk::ImageAspectFlags AspectForFormat(const vk::Format format)
{
	return format == vk::Format::eD32Sfloat
		? vk::ImageAspectFlags(vk::ImageAspectFlagBits::eDepth)
		: vk::ImageAspectFlags(vk::ImageAspectFlagBits::eColor);
}

} // anonymous namespace

NeuralPass::NeuralPass(std::shared_ptr<const ShaderGPU> shader,
                       vk::ExternalMemoryHandleTypeFlagBits externalMemoryHandleType,
                       std::string keyPrefix)
	: m_shader(std::move(shader))
	, m_externalMemoryHandleType(externalMemoryHandleType)
{
	if (!m_shader)
		throw std::invalid_argument("NeuralPass requires an uploaded neural shader");
	if (m_shader->GetType() != ShaderType::NEURAL)
		throw std::invalid_argument("NeuralPass requires an uploaded neural shader");
	const auto& manifest = m_shader->GetNeuralManifest();
	if (!manifest)
		throw std::invalid_argument("NeuralPass requires a published neural manifest");
	if (manifest->outputs.empty())
		throw std::invalid_argument("NeuralPass requires at least one output port");
	m_manifest = &*manifest;

	m_inputPorts.reserve(m_manifest->inputs.size());
	m_inputBindings.reserve(m_manifest->inputs.size());
	for (const NeuralPortSpec& spec : m_manifest->inputs)
	{
		InputPortRecord record;
		record.spec = &spec;

		render::NeuralInputBinding binding;
		binding.name = spec.name;
		binding.modelDType = spec.modelDType;
		switch (spec.kind)
		{
		case NeuralPortKind::Image:
		{
			const auto info = QueryNeuralFormat(spec.format);
			if (!info)
				throw std::invalid_argument(
					"NeuralPass input '" + spec.name + "' requires a supported image format");
			const GraphOutputTag tag{spec.format, spec.usage, GraphExtent::Render, GraphLayers::Single};
			record.image.key = keyPrefix + "::Input::" + spec.name;
			record.image.vkFormat = FormatFromTag(tag);
			record.image.channels = info->channels;
			record.image.bytesPerPixel = info->bytesPerPixel;
			record.image.storageDType = bridge::ParseDType(info->storageDType);
			binding.kind = render::NeuralBindingKind::Image;
			break;
		}
		case NeuralPortKind::Camera:
			binding.kind = render::NeuralBindingKind::Camera;
			break;
		case NeuralPortKind::Buffer:
			binding.kind = render::NeuralBindingKind::Buffer;
			break;
		}
		m_inputPorts.push_back(std::move(record));
		m_inputBindings.push_back(std::move(binding));
	}

	m_outputPorts.reserve(m_manifest->outputs.size());
	m_outputBindings.reserve(m_manifest->outputs.size());
	for (const NeuralPortSpec& spec : m_manifest->outputs)
	{
		if (spec.kind != NeuralPortKind::Image)
			throw std::invalid_argument(
				"NeuralPass output '" + spec.name + "' must be an image port");
		const auto info = QueryNeuralFormat(spec.format);
		if (!info)
			throw std::invalid_argument(
				"NeuralPass output '" + spec.name + "' requires a supported image format");

		OutputPortRecord record;
		record.spec = &spec;
		const GraphOutputTag tag{spec.format, spec.usage, GraphExtent::Render, GraphLayers::Single};
		record.image.key = keyPrefix + "::Output::" + spec.name;
		record.image.vkFormat = FormatFromTag(tag);
		record.image.channels = info->channels;
		record.image.bytesPerPixel = info->bytesPerPixel;
		record.image.storageDType = bridge::ParseDType(info->storageDType);
		m_outputPorts.push_back(std::move(record));

		render::NeuralOutputBinding binding;
		binding.name = spec.name;
		binding.modelDType = spec.modelDType;
		m_outputBindings.push_back(std::move(binding));
	}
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
	for (InputPortRecord& port : m_inputPorts)
	{
		port.image.image = nullptr;
		port.image.buffer = {};
		port.image.extent = vk::Extent2D{0, 0};
		port.image.size = 0;
		port.image.tensor = {};
	}
	for (OutputPortRecord& port : m_outputPorts)
	{
		port.image.image = nullptr;
		port.image.buffer = {};
		port.image.extent = vk::Extent2D{0, 0};
		port.image.size = 0;
		port.image.tensor = {};
	}
	for (render::NeuralInputBinding& binding : m_inputBindings)
	{
		binding.view = {};
		binding.tensor = {};
		binding.camera = {};
	}
	for (render::NeuralOutputBinding& binding : m_outputBindings)
	{
		binding.view = {};
		binding.tensor = {};
	}
	m_outputReady = false;
}

void NeuralPass::Cancel()
{
	ClearPendingState();
}

void NeuralPass::PrepareImagePort(ImagePortState& state,
                                  const NeuralPortSpec& spec,
                                  Image* image,
                                  const PassFrame& frame,
                                  const bool hostVisible,
                                  const vk::ExternalMemoryHandleTypeFlagBits handleType,
                                  std::optional<vk::Extent2D>& sharedExtent,
                                  const bool output)
{
	if (!image)
		throw std::runtime_error("NeuralPass requires connected image "
		                         + std::string(PortRole(output)) + " '" + spec.name + "'");

	const GraphOutputTag tag{spec.format, spec.usage, GraphExtent::Render, GraphLayers::Single};
	if (image->Format() != FormatFromTag(tag))
		throw std::runtime_error("NeuralPass " + std::string(PortRole(output)) + " '" + spec.name
		                         + "' format does not match the neural manifest");
	const vk::ImageUsageFlags usage = UsageFromTag(tag);
	const vk::ImageUsageFlags requiredTransfer = output
		? vk::ImageUsageFlags(vk::ImageUsageFlagBits::eTransferDst)
		: vk::ImageUsageFlags(vk::ImageUsageFlagBits::eTransferSrc);
	if (!(usage & requiredTransfer))
		throw std::runtime_error("NeuralPass " + std::string(PortRole(output)) + " '" + spec.name
		                         + "' manifest usage does not support the required transfer");
	if (image->ArrayLayers() != LayerCountFromTag(tag))
		throw std::runtime_error("NeuralPass " + std::string(PortRole(output)) + " '" + spec.name
		                         + "' requires a single-layer image");

	const vk::Extent2D extent = image->Extent();
	if (extent.width == 0 || extent.height == 0)
		throw std::runtime_error("NeuralPass requires a non-empty image extent");
	const vk::Extent2D renderExtent{frame.ctx.width, frame.ctx.height};
	if ((renderExtent.width != 0 || renderExtent.height != 0) && extent != renderExtent)
		throw std::runtime_error("NeuralPass " + std::string(PortRole(output)) + " '" + spec.name
		                         + "' extent does not match the render extent");
	if (sharedExtent && *sharedExtent != extent)
		throw std::runtime_error("NeuralPass requires matching image port extents");
	sharedExtent = extent;

	const vk::DeviceSize size =
		static_cast<vk::DeviceSize>(extent.width) * extent.height * state.bytesPerPixel;
	if (size == 0)
		throw std::runtime_error("NeuralPass requires a non-empty image extent");

	RenderCache::ExternalBufferLease lease = frame.cache.AcquireExternalBuffer(
		state.key, size, hostVisible, handleType, state.key.c_str());
	if (!lease || lease.size != size)
		throw std::runtime_error("NeuralPass failed to acquire matching external buffer for '"
		                         + spec.name + "'");

	state.image = image;
	state.buffer = lease;
	state.extent = extent;
	state.size = size;
	state.tensor.shape = {
		static_cast<int64_t>(extent.height),
		static_cast<int64_t>(extent.width),
		static_cast<int64_t>(state.channels),
	};
	state.tensor.dtype = state.storageDType;
}

void NeuralPass::PrepareGraphFrame(const PassFrame& frame)
{
	ClearPendingState();
	try
	{
		if (m_useExternalMemory && m_externalMemoryHandleType == vk::ExternalMemoryHandleTypeFlagBits{})
			throw std::runtime_error("NeuralPass external memory requires a handle type");

		const bool hostVisible = !m_useExternalMemory;
		const vk::ExternalMemoryHandleTypeFlagBits handleType =
			m_useExternalMemory ? m_externalMemoryHandleType : vk::ExternalMemoryHandleTypeFlagBits{};
		std::optional<vk::Extent2D> sharedExtent;

		for (size_t index = 0; index < m_inputPorts.size(); ++index)
		{
			InputPortRecord& port = m_inputPorts[index];
			const NeuralPortSpec& spec = *port.spec;
			render::NeuralInputBinding& binding = m_inputBindings[index];
			switch (spec.kind)
			{
			case NeuralPortKind::Image:
			{
				Image* image = frame.resources.Input(spec.name);
				if (!image)
					throw std::runtime_error(
						"NeuralPass requires connected image input '" + spec.name + "'");
				PrepareImagePort(port.image, spec, image, frame, hostVisible, handleType,
				                 sharedExtent, false);
				binding.view = port.image.buffer.view;
				binding.tensor = port.image.tensor;
				binding.camera = {};
				break;
			}
			case NeuralPortKind::Camera:
				binding.view = {};
				binding.tensor = {};
				binding.camera = {};
				break;
			case NeuralPortKind::Buffer:
				throw std::runtime_error(
					"NeuralPass buffer input '" + spec.name + "' is not supported yet");
			}
		}

		for (size_t index = 0; index < m_outputPorts.size(); ++index)
		{
			OutputPortRecord& port = m_outputPorts[index];
			const NeuralPortSpec& spec = *port.spec;
			Image* image = frame.resources.Output(spec.name);
			if (!image)
				throw std::runtime_error(
					"NeuralPass requires connected image output '" + spec.name + "'");
			PrepareImagePort(port.image, spec, image, frame, hostVisible, handleType,
			                 sharedExtent, true);
			render::NeuralOutputBinding& binding = m_outputBindings[index];
			binding.view = port.image.buffer.view;
			binding.tensor = port.image.tensor;
		}

		vk::DeviceSize totalBytes = 0;
		vk::Extent2D loggedExtent{0, 0};
		bool haveExtent = false;
		const auto addLogged = [&](const ImagePortState& state)
		{
			totalBytes += state.size;
			if (!haveExtent)
			{
				loggedExtent = state.extent;
				haveExtent = true;
			}
		};
		for (const InputPortRecord& port : m_inputPorts)
			if (port.spec->kind == NeuralPortKind::Image)
				addLogged(port.image);
		for (const OutputPortRecord& port : m_outputPorts)
			addLogged(port.image);

		if (m_useExternalMemory && haveExtent &&
		    (!m_externalBuffersLogged || m_loggedExternalSize != totalBytes))
		{
			NEURUS_LOG("[NeuralPass] shared GPU buffers " << loggedExtent.width << "x"
			           << loggedExtent.height << " (" << (m_inputPorts.size() + m_outputPorts.size())
			           << " ports)");
			m_loggedExternalSize = totalBytes;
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
	std::vector<GraphPortAccessOverride> overrides;
	size_t imageCount = 0;
	for (const NeuralPortSpec& spec : m_manifest->inputs)
		if (spec.kind == NeuralPortKind::Image)
			++imageCount;
	overrides.reserve(imageCount + m_manifest->outputs.size());

	for (const NeuralPortSpec& spec : m_manifest->inputs)
	{
		if (spec.kind != NeuralPortKind::Image)
			continue;
		overrides.push_back({spec.name, PortDirection::Input, GraphImageUsage::TransferRead,
		                     GraphAccessPhase::NeuralRead, std::nullopt});
	}
	for (const NeuralPortSpec& spec : m_manifest->outputs)
	{
		if (spec.kind != NeuralPortKind::Image)
			continue;
		overrides.push_back({spec.name, PortDirection::Output, GraphImageUsage::TransferWrite,
		                     GraphAccessPhase::NeuralWrite, std::nullopt});
	}
	return overrides;
}

void NeuralPass::CollectGraphAccesses(const PassFrame& frame,
                                      std::vector<GraphImageAccess>& images,
                                      std::vector<GraphBufferAccess>& buffers) const
{
	(void)images;
	(void)frame;
	for (const InputPortRecord& port : m_inputPorts)
	{
		if (port.spec->kind == NeuralPortKind::Image && !port.image.buffer.buffer)
			throw std::logic_error("NeuralPass::CollectGraphAccesses called before PrepareGraphFrame");
	}
	for (const OutputPortRecord& port : m_outputPorts)
	{
		if (!port.image.buffer.buffer)
			throw std::logic_error("NeuralPass::CollectGraphAccesses called before PrepareGraphFrame");
	}

	for (const InputPortRecord& port : m_inputPorts)
	{
		if (port.spec->kind != NeuralPortKind::Image)
			continue;
		GraphBufferAccess inputWrite;
		inputWrite.buffer = port.image.buffer.buffer;
		inputWrite.usage = GraphBufferUsage::TransferWrite;
		inputWrite.phase = GraphAccessPhase::NeuralRead;
		inputWrite.timing = GraphAccessTiming::Before;
		buffers.push_back(inputWrite);

		if (port.image.buffer.view.kind == bridge::ExternalMemoryKind::HostPointer)
		{
			GraphBufferAccess inputHostRead;
			inputHostRead.buffer = port.image.buffer.buffer;
			inputHostRead.usage = GraphBufferUsage::HostRead;
			inputHostRead.phase = GraphAccessPhase::NeuralRead;
			inputHostRead.timing = GraphAccessTiming::After;
			buffers.push_back(inputHostRead);
		}
	}

	for (const OutputPortRecord& port : m_outputPorts)
	{
		GraphBufferAccess outputExternalWrite;
		outputExternalWrite.buffer = port.image.buffer.buffer;
		outputExternalWrite.usage = port.image.buffer.hostVisible
			? GraphBufferUsage::HostWrite
			: GraphBufferUsage::ExternalWrite;
		outputExternalWrite.phase = GraphAccessPhase::NeuralWrite;
		outputExternalWrite.timing = GraphAccessTiming::Before;
		buffers.push_back(outputExternalWrite);

		GraphBufferAccess outputTransferRead;
		outputTransferRead.buffer = port.image.buffer.buffer;
		outputTransferRead.usage = GraphBufferUsage::TransferRead;
		outputTransferRead.phase = GraphAccessPhase::NeuralWrite;
		outputTransferRead.timing = GraphAccessTiming::Before;
		buffers.push_back(outputTransferRead);
	}
}

void NeuralPass::RecordRead(vk::CommandBuffer cmd)
{
	try
	{
		for (const InputPortRecord& port : m_inputPorts)
		{
			if (port.spec->kind != NeuralPortKind::Image)
				continue;
			const ImagePortState& state = port.image;
			if (!state.image || !state.buffer.buffer || state.size == 0)
				throw std::logic_error("NeuralPass::RecordRead called before PrepareGraphFrame");

			const vk::BufferImageCopy region({}, {}, {},
				vk::ImageSubresourceLayers(AspectForFormat(state.vkFormat), 0, 0, 1),
				vk::Offset3D{}, vk::Extent3D(state.extent.width, state.extent.height, 1));
			cmd.copyImageToBuffer(*state.image->ImageHandle(), vk::ImageLayout::eTransferSrcOptimal,
			                      state.buffer.buffer->buffer(), region);
		}
	}
	catch (...)
	{
		ClearPendingState();
		throw;
	}
}

void NeuralPass::MarkOutputReady()
{
	for (const OutputPortRecord& port : m_outputPorts)
	{
		if (!port.image.buffer.buffer || !port.image.image)
			throw std::logic_error("NeuralPass has no prepared output buffer");
	}
	m_outputReady = true;
	if (m_useExternalMemory && !m_externalExecutionLogged)
	{
		NEURUS_LOG("[NeuralPass] inference completed on shared GPU memory");
		m_externalExecutionLogged = true;
	}
}

void NeuralPass::RecordWrite(vk::CommandBuffer cmd)
{
	try
	{
		if (!m_outputReady)
			throw std::logic_error("NeuralPass has no staged output");
		for (const OutputPortRecord& port : m_outputPorts)
		{
			if (!port.image.image || !port.image.buffer.buffer)
				throw std::logic_error("NeuralPass has no staged output");
		}
		for (const OutputPortRecord& port : m_outputPorts)
		{
			const ImagePortState& state = port.image;
			const vk::BufferImageCopy region({}, {}, {},
				vk::ImageSubresourceLayers(AspectForFormat(state.vkFormat), 0, 0, 1),
				vk::Offset3D{}, vk::Extent3D(state.extent.width, state.extent.height, 1));
			cmd.copyBufferToImage(state.buffer.buffer->buffer(), *state.image->ImageHandle(),
			                      vk::ImageLayout::eTransferDstOptimal, region);
		}
		ClearPendingState();
	}
	catch (...)
	{
		ClearPendingState();
		throw;
	}
}

} // namespace neurus
