/**
 * @file CPUPorts.cpp
 * @brief Port extraction from ShaderStruct.
 */

#include "asset/data/render_graph/CPUPorts.hpp"

#include "asset/data/ShaderData.hpp"
#include "asset/data/render_graph/PassKinds.hpp"

#include <algorithm>
#include <array>
#include <set>
#include <utility>

namespace neurus {

namespace {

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
		if (shader.ubuffer_list.size() > 1)
			result.problems.push_back("custom compute passes support only one CameraUBO");
		for (const auto& block : shader.ubuffer_list)
		{
			if (!IsCustomComputeCameraBlock(block))
				result.problems.push_back("custom compute CameraUBO requires mat4 viewProj followed by mat4 view");
			bindings.insert(block.binding);
		}
		if (!shader.local_size_x || !shader.local_size_y || shader.local_size_z != 1)
			result.problems.push_back("custom compute workgroup must have positive X/Y dimensions and Z = 1");
	}
	if (custom || result.kind == "GeometryPass")
		for (const auto& block : shader.ubuffer_list)
			if (block.name == "CameraUBO" && block.binding >= 0
			    && (!custom || IsCustomComputeCameraBlock(block)))
				result.Add({block.varName.empty() ? block.name : block.varName,
					PortDirection::Input, "CameraUBO", static_cast<uint32_t>(block.binding), 0});
	for (const S_Uniform& uniform : shader.uniform_list)
	{
		const std::string type = UniformType(uniform);
		if (custom)
		{
			if (uniform.binding < 0 || uniform.count != 1 || uniform.name.find('[') != std::string::npos
			    || (type != "sampler2D" && type != "image2D"))
			{
				result.problems.push_back("unsupported custom compute descriptor '" + uniform.name + "'");
				continue;
			}
			if (!bindings.insert(uniform.binding).second)
				result.problems.push_back("duplicate custom compute binding " + std::to_string(uniform.binding));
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

bool IsCustomComputeCameraBlock(const S_StructDef& block)
{
	if (block.binding < 0 || block.name != "CameraUBO" || block.fields.size() != 2)
		return false;
	for (size_t i = 0; i < block.fields.size(); ++i)
	{
		const auto& field = block.fields[i];
		const auto type = field.typeName.empty() ? ShaderStruct::ParseType(field.type) : field.typeName;
		if (type != "mat4" || field.name != (i == 0 ? "viewProj" : "view"))
			return false;
	}
	return true;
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
