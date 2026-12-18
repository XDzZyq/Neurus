/**
 * @file GraphAccess.cpp
 * @brief Graph resource access mappings and port-derived access helpers.
 */

#include "render_graph/GraphAccess.hpp"

namespace neurus {

namespace {

/// @brief True for port types that name buffers rather than images.
bool IsBufferPortType(const std::string_view type)
{
	return type == "CameraUBO" || type == "UniformBuffer" || type == "StorageBuffer";
}

/// @brief True for port types that can never carry a graph image.
bool IsNonImagePortType(const std::string_view type)
{
	return IsBufferPortType(type) || type == "logical";
}

} // anonymous namespace

// ---------------------------------------------------------------------------
// Usage mappings
// ---------------------------------------------------------------------------

ImageState RequiredImageState(const GraphImageUsage usage)
{
	switch (usage)
	{
	case GraphImageUsage::SampledRead:
		return ImageState::ColorShaderRead;
	case GraphImageUsage::DepthSampledRead:
		return ImageState::DepthShaderRead;
	case GraphImageUsage::StorageWrite:
		return ImageState::ShaderWrite;
	case GraphImageUsage::ColorAttachment:
		return ImageState::ColorAttachment;
	case GraphImageUsage::DepthAttachment:
		return ImageState::DepthAttachment;
	case GraphImageUsage::TransferRead:
		return ImageState::TransferSrc;
	case GraphImageUsage::TransferWrite:
		return ImageState::TransferDst;
	}

	return ImageState::Undefined;
}

BufferState RequiredBufferState(const GraphBufferUsage usage)
{
	switch (usage)
	{
	case GraphBufferUsage::TransferRead:
		return BufferState::TransferSrc;
	case GraphBufferUsage::TransferWrite:
		return BufferState::TransferDst;
	case GraphBufferUsage::ShaderRead:
		return BufferState::ShaderRead;
	case GraphBufferUsage::HostRead:
		return BufferState::HostRead;
	case GraphBufferUsage::HostWrite:
		return BufferState::HostWrite;
	case GraphBufferUsage::ExternalWrite:
		return BufferState::General;
	}

	return BufferState::Undefined;
}

bool GraphImageUsageReads(const GraphImageUsage usage)
{
	switch (usage)
	{
	case GraphImageUsage::SampledRead:
	case GraphImageUsage::DepthSampledRead:
	case GraphImageUsage::ColorAttachment:
	case GraphImageUsage::DepthAttachment:
	case GraphImageUsage::TransferRead:
		return true;
	case GraphImageUsage::StorageWrite:
	case GraphImageUsage::TransferWrite:
		return false;
	}

	return false;
}

bool GraphImageUsageWrites(const GraphImageUsage usage)
{
	switch (usage)
	{
	case GraphImageUsage::StorageWrite:
	case GraphImageUsage::ColorAttachment:
	case GraphImageUsage::DepthAttachment:
	case GraphImageUsage::TransferWrite:
		return true;
	case GraphImageUsage::SampledRead:
	case GraphImageUsage::DepthSampledRead:
	case GraphImageUsage::TransferRead:
		return false;
	}

	return false;
}

bool GraphBufferUsageReads(const GraphBufferUsage usage)
{
	switch (usage)
	{
	case GraphBufferUsage::TransferRead:
	case GraphBufferUsage::ShaderRead:
	case GraphBufferUsage::HostRead:
		return true;
	case GraphBufferUsage::TransferWrite:
	case GraphBufferUsage::HostWrite:
	case GraphBufferUsage::ExternalWrite:
		return false;
	}

	return false;
}

bool GraphBufferUsageWrites(const GraphBufferUsage usage)
{
	switch (usage)
	{
	case GraphBufferUsage::TransferWrite:
	case GraphBufferUsage::HostWrite:
	case GraphBufferUsage::ExternalWrite:
		return true;
	case GraphBufferUsage::TransferRead:
	case GraphBufferUsage::ShaderRead:
	case GraphBufferUsage::HostRead:
		return false;
	}

	return false;
}

bool IsDepthImageFormat(const vk::Format format)
{
	switch (format)
	{
	case vk::Format::eD16Unorm:
	case vk::Format::eD16UnormS8Uint:
	case vk::Format::eD24UnormS8Uint:
	case vk::Format::eX8D24UnormPack32:
	case vk::Format::eD32Sfloat:
	case vk::Format::eD32SfloatS8Uint:
		return true;
	default:
		return false;
	}
}

// ---------------------------------------------------------------------------
// Port-derived access
// ---------------------------------------------------------------------------

void AppendPortImageAccess(const std::string_view portName,
                           const PortDirection direction,
                           const std::string_view portType,
                           Image* image,
                           const std::span<const GraphPortAccessOverride> overrides,
                           const GraphAccessPhase phaseForDefault,
                           std::vector<GraphImageAccess>& out)
{
	if (!image || IsNonImagePortType(portType))
		return;

	GraphImageUsage usage;
	if (direction == PortDirection::Input)
	{
		if (!IsSamplerPortType(portType))
			return;
		usage = IsDepthImageFormat(image->Format())
		            ? GraphImageUsage::DepthSampledRead
		            : GraphImageUsage::SampledRead;
	}
	else if (IsStorageImagePortType(portType))
	{
		usage = GraphImageUsage::StorageWrite;
	}
	else if (portType == "d32_sfloat")
	{
		usage = GraphImageUsage::DepthAttachment;
	}
	else
	{
		usage = GraphImageUsage::ColorAttachment;
	}

	GraphImageAccess access;
	access.image  = image;
	access.usage  = usage;
	access.phase  = phaseForDefault;
	access.timing = GraphAccessTiming::Before;

	for (const GraphPortAccessOverride& override : overrides)
	{
		if (override.port != portName)
			continue;
		access.usage               = override.usage;
		access.phase               = override.phase;
		access.clearWhenUndefined  = override.clearWhenUndefined;
		break;
	}

	out.push_back(access);
}

} // namespace neurus
