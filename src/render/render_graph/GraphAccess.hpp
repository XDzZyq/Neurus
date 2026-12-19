/**
 * @file GraphAccess.hpp
 * @brief Resource access declarations a graph node contributes to barrier planning.
 *
 * A pass states which images and buffers it reads or writes and how; RenderGraph
 * resolves concrete resources and plans explicit before/after barriers from
 * these declarations instead of passes issuing their own transitions.
 */

#pragma once

#include "../Image.hpp"
#include "../buffers/Buffer.hpp"
#include "asset/data/render_graph/CPUPorts.hpp"

#include <vulkan/vulkan.hpp>

#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace neurus {

/**
 * @brief Execution phase in which an access participates.
 */
enum class GraphAccessPhase
{
	Pass,        ///< The pass's normal Record().
	NeuralRead,  ///< NeuralPass's input readback half.
	NeuralWrite, ///< NeuralPass's output write half.
};

/**
 * @brief Whether an access operation is placed before or after its phase's work.
 */
enum class GraphAccessTiming
{
	Before,
	After,
};

/**
 * @brief How a graph node uses an image, mapped to a required ImageState.
 */
enum class GraphImageUsage
{
	SampledRead,      ///< ColorShaderRead, read-only.
	DepthSampledRead, ///< DepthShaderRead, read-only.
	StorageWrite,     ///< ShaderWrite, write-only.
	ColorAttachment,  ///< ColorAttachment, read and write.
	DepthAttachment,  ///< DepthAttachment, read and write.
	TransferRead,     ///< TransferSrc, read-only.
	TransferWrite,    ///< TransferDst, write-only.
};

/**
 * @brief One image access declared by a graph node.
 */
struct GraphImageAccess
{
	Image*                             image = nullptr;
	GraphImageUsage                    usage = GraphImageUsage::SampledRead;
	GraphAccessPhase                   phase = GraphAccessPhase::Pass;
	GraphAccessTiming                  timing = GraphAccessTiming::Before;
	std::optional<vk::ClearColorValue> clearWhenUndefined = std::nullopt;
};

/**
 * @brief How a graph node uses a buffer, mapped to a required BufferState.
 */
enum class GraphBufferUsage
{
	TransferRead,  ///< TransferSrc, read-only.
	TransferWrite, ///< TransferDst, write-only.
	ShaderRead,    ///< ShaderRead, read-only.
	HostRead,      ///< HostRead, read-only.
	HostWrite,     ///< Marks an external host write; no barrier command.
	ExternalWrite, ///< Marks an external device write; forces the next barrier.
	ExternalRead,  ///< Marks an external device read in General; forces visibility.
};

/**
 * @brief One buffer access declared by a graph node.
 */
struct GraphBufferAccess
{
	Buffer*           buffer = nullptr;
	GraphBufferUsage  usage = GraphBufferUsage::TransferWrite;
	GraphAccessPhase  phase = GraphAccessPhase::Pass;
	GraphAccessTiming timing = GraphAccessTiming::Before;
};

/**
 * @brief Replaces the default access derived for one pass port.
 */
struct GraphPortAccessOverride
{
	std::string_view                   port;
	PortDirection                      direction = PortDirection::Input;
	GraphImageUsage                    usage;
	GraphAccessPhase                   phase = GraphAccessPhase::Pass;
	std::optional<vk::ClearColorValue> clearWhenUndefined = std::nullopt;
};

/**
 * @brief Maps an image usage to the ImageState the planner transitions to.
 */
ImageState RequiredImageState(GraphImageUsage usage);

/**
 * @brief Maps a buffer usage to the BufferState the planner transitions to.
 *
 * ExternalWrite and ExternalRead carry no distinct destination state beyond the
 * conservative all-command General state used for external device access.
 */
BufferState RequiredBufferState(GraphBufferUsage usage);

/** @brief True when an image usage reads the image. */
bool GraphImageUsageReads(GraphImageUsage usage);

/** @brief True when an image usage writes the image. */
bool GraphImageUsageWrites(GraphImageUsage usage);

/** @brief True when a buffer usage reads the buffer. */
bool GraphBufferUsageReads(GraphBufferUsage usage);

/** @brief True when a buffer usage writes the buffer. */
bool GraphBufferUsageWrites(GraphBufferUsage usage);

/**
 * @brief True when a format is a depth or depth/stencil image format.
 *
 * Sampled reads of these formats require DepthShaderRead instead of
 * ColorShaderRead.
 */
bool IsDepthImageFormat(vk::Format format);

/**
 * @brief Appends the image access one port contributes to its node.
 *
 * Skips ports that carry no image: CameraUBO, buffer and logical port types,
 * and null images. A sampler input reads as DepthSampledRead for depth formats
 * and SampledRead otherwise; storage-image outputs write StorageWrite; a
 * d32_sfloat output uses DepthAttachment; every other connected image output
 * is a ColorAttachment. A matching override (name and direction) replaces the
 * default usage and phase and supplies the clear requirement. The appended
 * access always uses timing Before.
 *
 * @param portName       Port name matched against @p overrides.
 * @param direction      Port direction matched against @p overrides.
 * @param portType       Declared port type string.
 * @param image          Resolved image, or null when unconnected or logical.
 * @param overrides      Per-port overrides declared by the pass.
 * @param phaseForDefault Phase used when no override matches.
 * @param out            Receives the appended access.
 */
void AppendPortImageAccess(std::string_view portName,
                           PortDirection direction,
                           std::string_view portType,
                           Image* image,
                           std::span<const GraphPortAccessOverride> overrides,
                           GraphAccessPhase phaseForDefault,
                           std::vector<GraphImageAccess>& out);

} // namespace neurus
