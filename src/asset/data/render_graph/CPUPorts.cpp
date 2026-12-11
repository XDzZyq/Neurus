/**
 * @file CPUPorts.cpp
 * @brief Port extraction from ShaderStruct.
 */

#include "asset/data/render_graph/CPUPorts.hpp"

#include "asset/data/ShaderData.hpp"
#include "asset/data/render_graph/DataKinds.hpp"
#include "asset/data/render_graph/PassKinds.hpp"
#include "asset/data/shader/ShaderInterface.hpp"

#include <glslang/SPIRV/spirv.hpp11>

#include <algorithm>
#include <array>
#include <exception>
#include <set>
#include <utility>

namespace neurus {

namespace {

std::string CustomComputeProblem(const ShaderStruct& shader, const ShaderResourceInterface& compiled)
{
	if (!compiled.hasEntryPoint)
		return "compiled shader has no compute entry point";
	if (compiled.workgroupSize != std::array<uint32_t, 3>{shader.local_size_x, shader.local_size_y, shader.local_size_z})
		return "edited workgroup size does not match compiled shader; compile the shader first";
	std::set<uint32_t> compiledBindings;
	for (const auto& resource : compiled.resources)
	{
		const auto storage = resource.storage;
		if (!resource.binding || resource.descriptorSet != 0)
			return "custom compute supports only image descriptors and CameraUBO in set 0";
		if (!compiledBindings.insert(*resource.binding).second)
			return "duplicate compiled custom compute binding";
		if (storage == spv::StorageClass::Uniform)
		{
			const auto block = std::ranges::find_if(shader.ubuffer_list, [&](const auto& value) {
				return value.binding == static_cast<int>(*resource.binding);
			});
			if (block == shader.ubuffer_list.end() || !IsDataResourceBlock(*block))
				return "compiled uniform buffer has no matching data-resource declaration";
			const auto problem = DataResourceLayoutProblem(*FindDataResource(block->name), resource);
			if (!problem.empty())
				return problem;
			continue;
		}
		if (storage != spv::StorageClass::UniformConstant)
			return "custom compute supports only image descriptors and CameraUBO in set 0";
		const auto uniform = std::ranges::find_if(shader.uniform_list, [&](const S_Uniform& value) {
			return value.binding >= 0 && static_cast<uint32_t>(value.binding) == *resource.binding;
		});
		if (uniform == shader.uniform_list.end())
			return "compiled descriptor has no matching shader port; compile the shader first";
		const auto type = uniform->actualType.empty() ? ShaderStruct::ParseType(uniform->type) : uniform->actualType;
		auto layout = resource.layout;
		const bool sampled = type == "sampler2D";
		if (sampled)
		{
			if (layout.type != spv::Op::OpTypeSampledImage || layout.members.size() != 1)
				return "compiled input is not a non-array sampler2D";
			auto imageType = layout.members.front();
			layout = std::move(imageType);
		}
		else if (type != "image2D" || !resource.nonReadable || resource.nonWritable)
			return "compiled output must be a writeonly image2D";
		const auto& image = layout.operands;
		if (layout.type != spv::Op::OpTypeImage || image.size() < 6
		    || image[0] != static_cast<uint32_t>(spv::Dim::Dim2D) || image[1] != 0
		    || image[2] != 0 || image[3] != 0 || image[4] != (sampled ? 1u : 2u)
		    || layout.members.size() != 1 || layout.members[0].type != spv::Op::OpTypeFloat
		    || layout.members[0].operands != std::vector<uint32_t>{32})
			return "compiled image does not match the custom 2D color image contract";
		if (!sampled && uniform->imageFormat != "rgba16f" && uniform->imageFormat != "rgba8")
			return "unsupported custom compute storage image format";
		const auto format = sampled ? spv::ImageFormat::Unknown : uniform->imageFormat == "rgba16f"
		                  ? spv::ImageFormat::Rgba16f : spv::ImageFormat::Rgba8;
		if (image[5] != static_cast<uint32_t>(format))
			return "edited image format does not match compiled shader; compile the shader first";
	}
	for (const auto& uniform : shader.uniform_list)
	{
		if (uniform.binding < 0 || !compiledBindings.contains(static_cast<uint32_t>(uniform.binding)))
			return "shader port '" + uniform.name + "' has no matching compiled descriptor; compile the shader first";
	}
	for (const auto& block : shader.ubuffer_list)
		if (block.binding < 0 || !compiledBindings.contains(static_cast<uint32_t>(block.binding)))
			return "CameraUBO has no matching compiled descriptor; compile the shader first";
	return {};
}

/// @brief The GLSL type string of a uniform declaration.
std::string UniformType(const S_Uniform& uniform)
{
	if (!uniform.actualType.empty())
		return uniform.actualType;
	return ShaderStruct::ParseType(uniform.type);
}

/// @brief Adds the sampler and image uniforms of one stage.
void AddUniformPorts(CPUPorts& result, const ShaderStruct& shader)
{
	const bool custom = result.kind == "CustomComputePass";
	std::set<int> bindings;
	if (custom)
	{
		if (!shader.SB_list.empty() || !shader.push_constants.empty()
		    || !shader.spec_constants.empty())
			result.problems.push_back("custom compute passes support images and CameraUBO only, without storage buffers or push constants");
		for (const auto& block : shader.ubuffer_list)
		{
			if (!IsDataResourceBlock(block))
				result.problems.push_back("custom compute uniform buffers must match a supported data-resource contract");
		}
		if (!shader.local_size_x || !shader.local_size_y || shader.local_size_z != 1)
			result.problems.push_back("custom compute workgroup must have positive X/Y dimensions and Z = 1");
	}
	for (const auto& block : shader.ubuffer_list)
	{
		if (FindDataResource(block.name))
		{
			if (!IsDataResourceBlock(block))
				result.problems.push_back(block.name + " declaration does not match its data-resource contract");
			else
				result.Add({block.varName.empty() ? block.name : block.varName,
					PortDirection::Input, block.name, static_cast<uint32_t>(block.binding), 0});
		}
		if (block.binding >= 0 && !bindings.insert(block.binding).second)
			result.problems.push_back("duplicate uniform-buffer binding " + std::to_string(block.binding));
	}
	for (const auto& block : shader.SB_list)
		if (block.binding >= 0 && !bindings.insert(block.binding).second)
			result.problems.push_back("duplicate storage-buffer binding " + std::to_string(block.binding));
	for (const S_Uniform& uniform : shader.uniform_list)
	{
		const std::string type = UniformType(uniform);
		if (uniform.binding >= 0 && !bindings.insert(uniform.binding).second)
			result.problems.push_back("duplicate descriptor binding " + std::to_string(uniform.binding));
		if (custom)
		{
			if (uniform.binding < 0 || uniform.count != 1 || uniform.name.find('[') != std::string::npos
			    || (type != "sampler2D" && type != "image2D"))
			{
				result.problems.push_back("unsupported custom compute descriptor '" + uniform.name + "'");
				continue;
			}
			if (type == "image2D" && uniform.qualifiers != "writeonly")
				result.problems.push_back("custom compute output '" + uniform.name + "' must be writeonly");
		}
		// A negative binding is not a descriptor: a plain uniform, not a port.
		if (uniform.binding < 0)
			continue;

		CPUPort port;
		port.name      = uniform.name;
		port.type      = type;
		port.binding   = static_cast<uint32_t>(uniform.binding);
		port.location  = 0;

		if (IsSamplerPortType(type))
		{
			port.direction = PortDirection::Input;
			result.Add(port);
		}
		else if (IsStorageImagePortType(type))
		{
			port.direction = PortDirection::Output;
			if (custom)
			{
				port.tag = CustomComputeOutputTag(uniform.imageFormat);
				if (!port.tag)
					result.problems.push_back("unsupported custom compute output format for '" + uniform.name + "'");
			}
			result.Add(port);
		}
	}
}

/// @brief Adds a fragment stage's layout(location = N) out declarations.
void AddFragmentOutputs(CPUPorts& result, const ShaderStruct& shader)
{
	for (const S_IO& output : shader.pass_list)
	{
		CPUPort port;
		port.name      = output.name;
		port.direction = PortDirection::Output;
		port.type      = output.typeName.empty() ? ShaderStruct::ParseType(output.type)
		                                         : output.typeName;
		port.binding   = 0;
		port.location  = static_cast<uint32_t>(std::max(output.location, 0));
		result.Add(port);
	}
}

} // anonymous namespace

std::string CustomComputeShaderInterfaceProblem(const ShaderUnit& stage)
{
	try
	{
		return CustomComputeProblem(stage.parsed, ReflectShaderResources(stage.spv, ShaderType::COMPUTE));
	}
	catch (const std::exception& failure)
	{
		return std::string("Cannot reflect custom compute interface: ") + failure.what();
	}
}

bool IsDataResourceBlock(const S_StructDef& block)
{
	const auto* resource = FindDataResource(block.name);
	if (!resource || block.binding < 0 || block.fields.size() != resource->memberTypes.size())
		return false;
	for (size_t i = 0; i < block.fields.size(); ++i)
	{
		const auto& field = block.fields[i];
		const auto type = field.typeName.empty() ? ShaderStruct::ParseType(field.type) : field.typeName;
		if (type != resource->memberTypes[i] || field.name.find('[') != std::string::npos)
			return false;
	}
	return true;
}

std::string DataResourceLayoutProblem(const DataResourceInfo& info, const ShaderResource& resource)
{
	const std::string type(info.type);
	if (!resource.binding || resource.descriptorSet != 0 || resource.storage != spv::StorageClass::Uniform)
		return type + " must be a uniform buffer descriptor in set 0";
	const auto& layout = resource.layout;
	if (layout.type != spv::Op::OpTypeStruct || layout.members.size() != info.memberTypes.size())
		return type + " must contain exactly two column-major mat4 members";
	for (size_t i = 0; i < layout.members.size(); ++i)
	{
		const auto& matrix = layout.members[i];
		if (info.memberTypes[i] != "mat4" || matrix.type != spv::Op::OpTypeMatrix
		    || matrix.operands != std::vector<uint32_t>{4} || matrix.offset != i * 64
		    || matrix.matrixStride != 16 || matrix.rowMajor || matrix.members.size() != 1)
			return type + " matrix layout must match std140 column-major mat4 at offsets 0 and 64";
		const auto& column = matrix.members.front();
		if (column.type != spv::Op::OpTypeVector || column.operands != std::vector<uint32_t>{4}
		    || column.members.size() != 1 || column.members[0].type != spv::Op::OpTypeFloat
		    || column.members[0].operands != std::vector<uint32_t>{32})
			return type + " matrices must contain 32-bit floats";
	}
	return {};
}

const CPUPort* CPUPorts::Find(const std::string_view name,
                               const PortDirection direction) const
{
	for (const CPUPort& port : ports)
	{
		if (port.direction == direction && port.name == name)
			return &port;
	}
	return nullptr;
}

const CPUPort* CPUPorts::FindRole(const CPUPort& role) const
{
	for (const CPUPort& port : ports)
	{
		if (port.direction == role.direction && port.type == role.type
		    && port.binding == role.binding && port.location == role.location)
			return &port;
	}
	return nullptr;
}

bool CPUPorts::SameRoles(const CPUPorts& other) const
{
	if (ports.size() != other.ports.size())
	{
		return false;
	}
	for (const CPUPort& port : other.ports)
	{
		if (!FindRole(port))
			return false;
	}
	return true;
}

bool CPUPorts::MatchesPassRoles(const CPUPorts& required) const
{
	for (const auto& port : required.ports)
		if (!FindRole(port))
			return false;
	for (const auto& port : ports)
		if (!required.FindRole(port) && !IsDataResourceInput(port))
			return false;
	return true;
}

void CPUPorts::Add(const CPUPort& port)
{
	const CPUPort* existing = Find(port.name, port.direction);
	if (!existing)
	{
		ports.push_back(port);
	}
	else if (existing->type != port.type || existing->binding != port.binding
	         || existing->location != port.location)
	{
		problems.push_back("port '" + port.name + "' is declared twice with different descriptor identity");
	}
}

void CPUPorts::Merge(const CPUPorts& other)
{
	for (const CPUPort& port : other.ports)
	{
		Add(port);
	}
	problems.insert(problems.end(), other.problems.begin(), other.problems.end());
}

void AddDeclaredPassPorts(CPUPorts& ports, const PassKindInfo& kind)
{
	for (const DeclaredPort& port : kind.declaredPorts)
	{
		ports.Add({std::string(port.name), port.direction, std::string(port.type), 0, port.location});
	}
}

std::vector<std::string> PassExternalInputs(const std::string_view passKind)
{
	const PassKindInfo* kind = FindPassKind(passKind);
	if (!kind)
	{
		return {};
	}
	return {kind->externalInputs.begin(), kind->externalInputs.end()};
}

std::vector<CPUPort> CPUPorts::Inputs() const
{
	std::vector<CPUPort> inputs;
	for (const CPUPort& port : ports)
	{
		if (port.direction == PortDirection::Input)
			inputs.push_back(port);
	}
	return inputs;
}

std::vector<CPUPort> CPUPorts::Outputs() const
{
	std::vector<CPUPort> outputs;
	for (const CPUPort& port : ports)
	{
		if (port.direction == PortDirection::Output)
			outputs.push_back(port);
	}
	return outputs;
}

bool IsSamplerPortType(const std::string_view type)
{
	return type.starts_with("sampler");
}

bool IsStorageImagePortType(const std::string_view type)
{
	return type.starts_with("image");
}

std::optional<GraphOutputTag> CustomComputeOutputTag(const std::string_view imageFormat)
{
	if (imageFormat == "rgba16f")
		return GraphOutputTag{GraphFormat::Rgba16f, GraphUsage::StorageSampled};
	if (imageFormat == "rgba8")
		return GraphOutputTag{GraphFormat::Rgba8Unorm, GraphUsage::StorageSampled};
	return std::nullopt;
}

CPUPorts ExtractPassPorts(std::string kind,
                           const std::span<const ShaderData* const> shaders,
                           const std::span<const CPUPort> declaredOutputs)
{
	CPUPorts result;
	result.kind = std::move(kind);

	constexpr std::array<ShaderType, 4> kStages = {
		ShaderType::VERTEX,
		ShaderType::FRAGMENT,
		ShaderType::COMPUTE,
		ShaderType::GEOMETRY,
	};

	for (const ShaderData* shader : shaders)
	{
		if (!shader)
			continue;

		for (const ShaderType stage : kStages)
		{
			if (!shader->HasStage(stage))
				continue;

			const ShaderUnit* unit = shader->FindStage(stage);
			if (!unit)
				continue;

			if (stage == ShaderType::FRAGMENT)
				AddFragmentOutputs(result, unit->parsed);

			AddUniformPorts(result, unit->parsed);
		}
	}

	for (const CPUPort& declared : declaredOutputs)
		result.Add(declared);
	if (result.kind == "CustomComputePass" && (result.Inputs().empty() || result.Outputs().empty()))
		result.problems.push_back("custom compute passes require at least one input and one output");

	return result;
}

} // namespace neurus
