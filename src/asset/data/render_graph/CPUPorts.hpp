/**
 * @file CPUPorts.hpp
 * @brief Derives a pass's image and camera ports from its parsed shader IR.
 *
 * Stage 1 does not reflect SPIR-V: ShaderStruct already carries the fragment
 * pass_list and the sampler/image uniform declarations, so those are the ports.
 * Vertex attributes and inter-stage varyings are never ports.
 */

#pragma once

#include "asset/data/render_graph/GraphOutputTag.hpp"

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace neurus {

class ShaderData;
struct PassKindInfo;
struct S_StructDef;
struct ShaderUnit;

/// The optional engine-owned camera block accepted by custom compute passes.
bool IsCustomComputeCameraBlock(const S_StructDef& block);

/// Checks compiled resources against the graph's custom image and camera contract.
std::string CustomComputeShaderInterfaceProblem(const ShaderUnit& stage);

/**
 * @brief Direction of one resource port in the graph.
 */
enum class PortDirection
{
	Input,
	Output,
};

/**
 * @brief Port declaration or CPU graph socket payload.
 *
 * A fragment output has a @c location and binding 0; a compute image or sampler
 * has a @c binding and location 0. @c type is the GLSL type string, so the
 * renderer can choose a descriptor type without re-reading the shader.
 * The image tag belongs to an output socket. Custom compute declarations also
 * supply the tag derived from their storage-image format qualifier.
 */
struct CPUPort
{
	std::string   name;
	PortDirection direction = PortDirection::Input;
	std::string   type;          ///< "sampler2D", "image2DArray", "vec4", "uint", "CameraUBO"
	uint32_t      binding = 0;   ///< set-0 binding; 0 for a fragment output
	uint32_t      location = 0;  ///< fragment output location or logical role index; 0 otherwise

	std::optional<GraphOutputTag> tag = std::nullopt;
	bool          optional = false; ///< Input may remain unconnected.

	bool operator==(const CPUPort&) const = default;
};

/**
 * @brief The ports of one pass, merged over every stage of every shader it owns.
 */
struct CPUPorts
{
	std::string             kind;
	std::vector<CPUPort>    ports;
	std::vector<std::string> problems;  ///< conflicting duplicate declarations

	/**
	 * @brief Finds a port by name and direction.
	 * @return Non-owning pointer, or nullptr when absent.
	 */
	const CPUPort* Find(std::string_view name, PortDirection direction) const;

	/// @brief Finds a shader port by binding or fragment location, type and direction.
	const CPUPort* FindRole(const CPUPort& role) const;

	/**
	 * @brief True when both sets declare the same descriptor roles.
	 *
	 * Compares by role, not by name: a shader may rename its ports as long as
	 * every role keeps its direction, type, binding and location. A different
	 * role count or a role missing from this set makes the contract differ.
	 * @param other Contract to compare against.
	 */
	bool SameRoles(const CPUPorts& other) const;

	/// @brief Includes a declaration, recording a conflict if the same port differs.
	void Add(const CPUPort& port);

	/// @brief Includes another shader's ports and any diagnostics it carries.
	void Merge(const CPUPorts& other);

	/// @brief Every input port, in declaration order.
	std::vector<CPUPort> Inputs() const;

	/// @brief Every output port, in declaration order.
	std::vector<CPUPort> Outputs() const;
};

/// @brief Adds the kind's ports without a shader binding, such as depth and shadow dependencies.
void AddDeclaredPassPorts(CPUPorts& ports, const PassKindInfo& kind);

/// @brief Returns the kind's externally resolved inputs from the built-in catalog.
std::vector<std::string> PassExternalInputs(std::string_view passKind);

/// @brief True for a GLSL type that binds as a combined image sampler.
bool IsSamplerPortType(std::string_view type);

/// @brief True for a GLSL type that binds as a storage image.
bool IsStorageImagePortType(std::string_view type);

/// @brief True for a port type that names a buffer descriptor rather than an image.
bool IsBufferPortType(std::string_view type);

/**
 * @brief Descriptor family named by a buffer port type.
 */
enum class BufferPortDescriptor
{
	UniformBuffer, ///< Uniform buffer descriptor (CameraUBO, UniformBuffer).
	StorageBuffer, ///< Storage buffer descriptor (StorageBuffer).
};

/// @brief Maps a buffer port type to its descriptor family, or nullopt when it is not one.
std::optional<BufferPortDescriptor> BufferPortDescriptorFor(std::string_view type);

/// @brief Allocation policy for a supported custom compute storage image, or null for an unsupported format.
std::optional<GraphOutputTag> CustomComputeOutputTag(std::string_view imageFormat);

/**
 * @brief Extracts ports from every stage of every shader a pass owns.
 *
 * Graphics: a fragment stage's pass_list entries are outputs; sampler uniforms
 * in any stage are inputs. Compute: sampler uniforms are inputs and image
 * uniforms are outputs. Geometry and custom compute CameraUBO declarations are
 * typed inputs named after the block instance (or block name when unnamed).
 * Other buffers, plain uniforms and non-image arrays are not ports.
 * @p declaredOutputs carries outputs a pass writes without a shader
 * binding, such as the G-Buffer depth or the per-light shadow bundle.
 *
 * A duplicate (direction, name) pair with a differing type, binding or location
 * is recorded in @c problems rather than silently choosing one declaration.
 *
 * @param kind             Pass kind, stored for diagnostics.
 * @param shaders          Shaders owned by the pass; null entries are skipped.
 * @param declaredOutputs  Extra outputs that have no shader declaration.
 */
CPUPorts ExtractPassPorts(std::string kind,
                           std::span<const ShaderData* const> shaders,
                           std::span<const CPUPort> declaredOutputs = {});

} // namespace neurus
