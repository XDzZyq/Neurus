/**
 * @file ShaderInterface.hpp
 * @brief Generic CPU reflection and validation of compiled shader interfaces.
 */
#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace spv {
enum class Op : unsigned;
enum class StorageClass : unsigned;
}

namespace neurus {

enum class ShaderType;
struct ShaderUnit;
class ShaderStruct;

/// A recursive SPIR-V type layout, independent of names and compiler-assigned IDs.
struct ShaderResourceLayout
{
	spv::Op type{};
	/// Literal type operands; referenced types are in members and array lengths are resolved.
	std::vector<uint32_t> operands;
	std::vector<ShaderResourceLayout> members;
	uint32_t arrayStride = 0;
	uint32_t offset = 0;
	uint32_t matrixStride = 0;
	bool rowMajor = false;

	bool operator==(const ShaderResourceLayout&) const = default;
};

/// A compiled descriptor or push-constant variable, with no graph binding policy.
struct ShaderResource
{
	spv::StorageClass storage{};
	uint32_t descriptorSet = 0;
	std::optional<uint32_t> binding;
	bool nonReadable = false;
	bool nonWritable = false;
	ShaderResourceLayout layout;
};

struct ShaderResourceInterface
{
	bool hasEntryPoint = false;
	std::array<uint32_t, 3> workgroupSize{};
	/// Retains every declaration, including duplicate descriptor bindings.
	std::vector<ShaderResource> resources;
};

/// Reflects generic descriptors, push data and workgroup size; malformed bytecode throws.
ShaderResourceInterface ReflectShaderResources(std::span<const uint32_t> words, ShaderType stage);

/// Reads only runtime interface declarations from a compiled built-in stage.
ShaderStruct ReflectBuiltInShaderInterface(std::span<const uint32_t> words, ShaderType stage);

/// Returns a diagnostic if a shader changes the built-in pass's descriptors, push data or attachment interface.
/// Additional descriptors must be validated by the caller against its resource contracts.
std::string PassShaderInterfaceProblem(const ShaderUnit& expected, const ShaderUnit& selected, ShaderType stage,
                                      std::span<const ShaderResource> validatedDescriptors = {});

std::string PassShaderInterfaceProblem(const ShaderStruct& expected, std::span<const uint32_t> expectedSpv,
                                       const ShaderStruct& selected, std::span<const uint32_t> selectedSpv,
                                       ShaderType stage, std::span<const ShaderResource> validatedDescriptors = {});

/** Checks that every user fragment input has a compatible vertex output. */
bool ValidateRenderShaderInterface(std::span<const uint32_t> vertex,
                                  std::span<const uint32_t> fragment,
                                  std::string& error);

} // namespace neurus
