#include "NeuralPass.hpp"

#include "render/Image.hpp"
#include "render/RenderCache.hpp"
#include "render/buffers/Buffer.hpp"
#include "render/render_graph/ResourceTag.hpp"
#include "render/resources/ShaderGPU.hpp"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace neurus {

namespace {

const char* PortRole(const bool output)
{
	return output ? "output" : "input";
}

VkImageAspectFlags AspectForFormat(const vk::Format format)
{
	return format == vk::Format::eD32Sfloat
		? VK_IMAGE_ASPECT_DEPTH_BIT
		: VK_IMAGE_ASPECT_COLOR_BIT;
}

[[noreturn]] void BufferError(const NeuralPortSpec& spec, const std::string& detail)
{
	throw std::runtime_error("NeuralPass buffer input '" + spec.name + "' " + detail);
}

/// @brief Integer exponentiation root; returns 0 when @p value is not an exact power.
std::uint64_t IntegerRoot(const std::uint64_t value, const std::size_t exponent)
{
	if (value == 0)
		return 0;
	if (exponent <= 1)
		return value;
	if (value == 1)
		return 1;

	std::uint64_t low = 1;
	std::uint64_t high = value;
	while (low <= high)
	{
		const std::uint64_t middle = low + (high - low) / 2;
		std::uint64_t power = 1;
		bool overflow = false;
		for (std::size_t index = 0; index < exponent; ++index)
		{
			if (power > value / middle)
			{
				overflow = true;
				break;
			}
			power *= middle;
		}
		if (overflow || power > value)
			high = middle - 1;
		else if (power < value)
			low = middle + 1;
		else
			return middle;
	}
	return 0;
}

/// @brief Resolves a manifest buffer shape against the logical byte size.
std::vector<int64_t> ResolveBufferShape(const NeuralPortSpec& spec,
                                        const bridge::DType dtype,
                                        const vk::DeviceSize logicalBytes)
{
	const std::uint64_t elementBytes = bridge::ToDLPack(dtype).bits / 8;
	if (elementBytes == 0)
		BufferError(spec, "requires a dtype with a non-zero element size");

	std::optional<std::string> symbol;
	std::size_t symbolOccurrences = 0;
	std::uint64_t staticProduct = 1;
	for (const NeuralDimension& dimension : spec.shape)
	{
		if (const auto* extent = std::get_if<std::int64_t>(&dimension))
		{
			if (*extent <= 0)
				BufferError(spec, "shape dimensions must be positive");
			const auto value = static_cast<std::uint64_t>(*extent);
			if (staticProduct > std::numeric_limits<std::uint64_t>::max() / value)
				BufferError(spec, "shape overflows the supported tensor size");
			staticProduct *= value;
		}
		else
		{
			const std::string& name = std::get<std::string>(dimension);
			if (!symbol)
				symbol = name;
			else if (*symbol != name)
				BufferError(spec, "shape must use a single dynamic symbol (found '"
				                      + *symbol + "' and '" + name + "')");
			++symbolOccurrences;
		}
	}
	if (staticProduct > std::numeric_limits<std::uint64_t>::max() / elementBytes)
		BufferError(spec, "shape overflows the supported tensor size");
	const std::uint64_t unitBytes = staticProduct * elementBytes;
	if (unitBytes == 0)
		BufferError(spec, "shape produces a zero-byte tensor");

	const std::uint64_t bytes = static_cast<std::uint64_t>(logicalBytes);
	std::uint64_t resolved = 0;
	if (!symbol)
	{
		if (bytes != unitBytes)
			BufferError(spec, "byte size " + std::to_string(bytes)
			                      + " does not match its shape (" + std::to_string(unitBytes)
			                      + " bytes expected)");
	}
	else
	{
		if (bytes % unitBytes != 0)
			BufferError(spec, "byte size " + std::to_string(bytes)
			                      + " is not divisible by its static element size "
			                      + std::to_string(unitBytes) + " bytes");
		const std::uint64_t quotient = bytes / unitBytes;
		if (quotient == 0)
			BufferError(spec, "byte size " + std::to_string(bytes)
			                      + " does not resolve a positive dynamic dimension");
		resolved = symbolOccurrences == 1 ? quotient
		                                  : IntegerRoot(quotient, symbolOccurrences);
		if (resolved == 0)
			BufferError(spec, "byte size " + std::to_string(bytes)
			                      + " does not resolve a positive integer for dynamic symbol '"
			                      + *symbol + "'");
		if (resolved > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()))
			BufferError(spec, "inferred dynamic dimension exceeds the supported range");
	}

	std::vector<int64_t> shape;
	shape.reserve(spec.shape.size());
	for (const NeuralDimension& dimension : spec.shape)
	{
		if (const auto* extent = std::get_if<std::int64_t>(&dimension))
			shape.push_back(*extent);
		else
			shape.push_back(static_cast<std::int64_t>(resolved));
	}
	return shape;
}

} // anonymous namespace

NeuralPass::NeuralPass(std::shared_ptr<const ShaderGPU> shader, std::string keyPrefix)
	: m_shader(std::move(shader))
	, m_keyPrefix(std::move(keyPrefix))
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
			record.image.key = m_keyPrefix + "::Input::" + spec.name;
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
		record.image.key = m_keyPrefix + "::Output::" + spec.name;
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

void NeuralPass::SetNeuralBackend(const bridge::BackendSelection& selection)
{
	m_selection = selection;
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
		port.image.buffer.reset();
		port.image.extent = vk::Extent2D{0, 0};
		port.image.size = 0;
		port.image.tensor = {};
		port.buffer.source = nullptr;
		port.buffer.descriptor = vk::DescriptorBufferInfo{};
		port.buffer.logicalSize = 0;
		port.buffer.buffer.reset();
		port.buffer.tensor = {};
	}
	for (OutputPortRecord& port : m_outputPorts)
	{
		port.image.image = nullptr;
		port.image.buffer.reset();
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

	std::shared_ptr<bridge::ExternalBuffer> buffer =
		frame.cache.AcquireNeuralBuffer(state.key, size, m_selection);
	if (!buffer || buffer->ByteSize() != static_cast<std::uint64_t>(size))
		throw std::runtime_error("NeuralPass failed to acquire matching neural transport buffer for '"
		                         + spec.name + "'");

	state.image = image;
	state.buffer = std::move(buffer);
	state.extent = extent;
	state.size = size;
	state.tensor.shape = {
		static_cast<int64_t>(extent.height),
		static_cast<int64_t>(extent.width),
		static_cast<int64_t>(state.channels),
	};
	state.tensor.dtype = state.storageDType;
}

void NeuralPass::PrepareBufferPort(BufferPortState& state,
                                   const NeuralPortSpec& spec,
                                   const PassFrame& frame)
{
	const vk::DescriptorBufferInfo* descriptor = frame.resources.InputBuffer(spec.name);
	if (!descriptor)
		throw std::runtime_error("NeuralPass requires connected buffer input '" + spec.name + "'");
	Buffer* tracked = const_cast<Buffer*>(frame.resources.InputBufferResource(spec.name));
	if (!tracked)
		throw std::runtime_error("NeuralPass buffer input '" + spec.name
		                         + "' requires a tracked data-node buffer resource");
	if (!descriptor->buffer)
		throw std::runtime_error("NeuralPass buffer input '" + spec.name
		                         + "' has no buffer descriptor");
	if (descriptor->offset > tracked->size())
		throw std::runtime_error("NeuralPass buffer input '" + spec.name
		                         + "' descriptor offset exceeds its buffer size");
	vk::DeviceSize logicalBytes = descriptor->range;
	if (logicalBytes == VK_WHOLE_SIZE)
	{
		logicalBytes = tracked->size() - descriptor->offset;
	}
	else if (logicalBytes > tracked->size() - descriptor->offset)
	{
		throw std::runtime_error("NeuralPass buffer input '" + spec.name
		                         + "' descriptor range exceeds its buffer size");
	}
	if (logicalBytes == 0)
		throw std::runtime_error("NeuralPass buffer input '" + spec.name
		                         + "' has an empty buffer (zero logical bytes)");

	const std::string& dtypeName =
		!spec.storageDType.empty() ? spec.storageDType : spec.modelDType;
	if (dtypeName.empty())
		throw std::runtime_error("NeuralPass buffer input '" + spec.name + "' requires a dtype");
	bridge::DType dtype = bridge::DType::Float32;
	try
	{
		dtype = bridge::ParseDType(dtypeName);
	}
	catch (const std::exception& error)
	{
		throw std::runtime_error("NeuralPass buffer input '" + spec.name
		                         + "' has unsupported dtype '" + dtypeName + "': "
		                         + error.what());
	}

	bridge::TensorSpec tensor;
	tensor.shape = ResolveBufferShape(spec, dtype, logicalBytes);
	tensor.dtype = dtype;
	std::size_t tensorBytes = 0;
	try
	{
		tensorBytes = tensor.ByteSize();
	}
	catch (const std::exception& error)
	{
		throw std::runtime_error("NeuralPass buffer input '" + spec.name
		                         + "' has an invalid tensor shape: " + error.what());
	}
	if (static_cast<std::uint64_t>(tensorBytes) != static_cast<std::uint64_t>(logicalBytes))
		throw std::runtime_error("NeuralPass buffer input '" + spec.name
		                         + "' resolved tensor size does not match its byte size");

	const std::string key = m_keyPrefix + "::Buffer::" + spec.name;
	std::shared_ptr<bridge::ExternalBuffer> buffer =
		frame.cache.AcquireNeuralBuffer(key, logicalBytes, m_selection);
	if (!buffer || buffer->ByteSize() != static_cast<std::uint64_t>(logicalBytes))
		throw std::runtime_error("NeuralPass buffer input '" + spec.name
		                         + "' failed to acquire matching neural transport buffer");

	state.source = tracked;
	state.descriptor = *descriptor;
	state.logicalSize = logicalBytes;
	state.buffer = std::move(buffer);
	state.tensor = std::move(tensor);
}

void NeuralPass::PrepareGraphFrame(const PassFrame& frame)
{
	ClearPendingState();
	try
	{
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
				PrepareImagePort(port.image, spec, image, frame, sharedExtent, false);
				binding.view = port.image.buffer->View();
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
			{
				PrepareBufferPort(port.buffer, spec, frame);
				binding.view = port.buffer.buffer->View();
				binding.tensor = port.buffer.tensor;
				binding.camera = {};
				break;
			}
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
			PrepareImagePort(port.image, spec, image, frame, sharedExtent, true);
			render::NeuralOutputBinding& binding = m_outputBindings[index];
			binding.view = port.image.buffer->View();
			binding.tensor = port.image.tensor;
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
		switch (port.spec->kind)
		{
		case NeuralPortKind::Image:
			if (!port.image.image || !port.image.buffer || port.image.size == 0)
				throw std::logic_error(
					"NeuralPass::CollectGraphAccesses called before PrepareGraphFrame");
			break;
		case NeuralPortKind::Buffer:
			if (!port.buffer.source || !port.buffer.buffer || port.buffer.logicalSize == 0)
				throw std::logic_error(
					"NeuralPass::CollectGraphAccesses called before PrepareGraphFrame");
			break;
		case NeuralPortKind::Camera:
			break;
		}
	}
	for (const OutputPortRecord& port : m_outputPorts)
	{
		if (!port.image.image || !port.image.buffer || port.image.size == 0)
			throw std::logic_error("NeuralPass::CollectGraphAccesses called before PrepareGraphFrame");
	}

	for (const InputPortRecord& port : m_inputPorts)
	{
		if (port.spec->kind != NeuralPortKind::Buffer)
			continue;

		GraphBufferAccess sourceRead;
		sourceRead.buffer = port.buffer.source;
		sourceRead.usage = GraphBufferUsage::TransferRead;
		sourceRead.phase = GraphAccessPhase::NeuralRead;
		sourceRead.timing = GraphAccessTiming::Before;
		buffers.push_back(sourceRead);
	}
}

void NeuralPass::RecordRead(vk::CommandBuffer cmd)
{
	try
	{
		const VkCommandBuffer rawCmd = static_cast<VkCommandBuffer>(cmd);
		for (const InputPortRecord& port : m_inputPorts)
		{
			if (port.spec->kind == NeuralPortKind::Image)
			{
				const ImagePortState& state = port.image;
				if (!state.image || !state.buffer || state.size == 0)
					throw std::logic_error("NeuralPass::RecordRead called before PrepareGraphFrame");
				const bridge::ExternalImageCopyRegion region{
					static_cast<VkImage>(*state.image->ImageHandle()),
					static_cast<VkFormat>(state.vkFormat),
					AspectForFormat(state.vkFormat),
					VkExtent2D{state.extent.width, state.extent.height}};
				state.buffer->RecordImageToBuffer(rawCmd, region);
				continue;
			}
			if (port.spec->kind != NeuralPortKind::Buffer)
				continue;

			const BufferPortState& state = port.buffer;
			if (!state.source || !state.buffer || state.logicalSize == 0)
				throw std::logic_error("NeuralPass::RecordRead called before PrepareGraphFrame");
			state.buffer->RecordBufferToBuffer(
				rawCmd,
				static_cast<VkBuffer>(state.source->buffer()),
				static_cast<VkDeviceSize>(state.descriptor.offset),
				static_cast<VkDeviceSize>(state.logicalSize));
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
		if (!port.image.image || !port.image.buffer || port.image.size == 0)
			throw std::logic_error("NeuralPass has no prepared output buffer");
	}
	m_outputReady = true;
}

void NeuralPass::RecordWrite(vk::CommandBuffer cmd)
{
	try
	{
		if (!m_outputReady)
			throw std::logic_error("NeuralPass has no staged output");
		for (const OutputPortRecord& port : m_outputPorts)
		{
			if (!port.image.image || !port.image.buffer || port.image.size == 0)
				throw std::logic_error("NeuralPass has no staged output");
		}
		const VkCommandBuffer rawCmd = static_cast<VkCommandBuffer>(cmd);
		for (const OutputPortRecord& port : m_outputPorts)
		{
			const ImagePortState& state = port.image;
			const bridge::ExternalImageCopyRegion region{
				static_cast<VkImage>(*state.image->ImageHandle()),
				static_cast<VkFormat>(state.vkFormat),
				AspectForFormat(state.vkFormat),
				VkExtent2D{state.extent.width, state.extent.height}};
			state.buffer->RecordBufferToImage(rawCmd, region);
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
