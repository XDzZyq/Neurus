/**
 * @file ShaderInterface.cpp
 * @brief Reflects SPIR-V stage locations without GPU or renderer dependencies.
 */
#include "asset/data/shader/ShaderInterface.hpp"
#include "asset/data/ShaderData.hpp"
#include "asset/data/render_graph/CPUPorts.hpp"

#include <glslang/SPIRV/spirv.hpp11>

#include <algorithm>
#include <array>
#include <map>
#include <tuple>
#include <optional>
#include <set>
#include <stdexcept>
#include <utility>
#include <vector>

namespace neurus {
namespace {

struct Decoration
{
	std::optional<uint32_t> location;
	uint32_t component = 0;
	bool builtin = false;
	std::optional<uint32_t> binding;
	uint32_t descriptorSet = 0;
	uint32_t arrayStride = 0;
	uint32_t matrixStride = 0;
	uint32_t offset = 0;
	bool rowMajor = false;
	bool nonReadable = false;
	bool nonWritable = false;
};

struct Type
{
	spv::Op op;
	std::vector<uint32_t> operands;
};

// Names and compiler-assigned type IDs can change between compilations. The
// byte layout behind a descriptor or a push-constant pointer must still match.
struct BufferLayout
{
	spv::Op type;
	std::vector<uint32_t> operands;
	std::vector<BufferLayout> members;
	uint32_t arrayStride = 0;
	uint32_t offset = 0;
	uint32_t matrixStride = 0;
	bool rowMajor = false;

	bool operator==(const BufferLayout&) const = default;
};

using Binding = std::tuple<spv::StorageClass, uint32_t, uint32_t>;

// A 64-bit scalar occupies two component slots. Keeping scalar type information
// per slot also permits legal packing of independent variables with Component.
using Slot = std::pair<uint32_t, uint32_t>;
using Interface = std::map<Slot, std::pair<spv::Op, std::vector<uint32_t>>>;

class StageInterface
{
public:
	StageInterface(std::span<const uint32_t> words, spv::ExecutionModel model)
	{
		if (words.size() < 5 || words[0] != spv::MagicNumber)
			throw std::runtime_error("invalid SPIR-V header");
		for (size_t offset = 5; offset < words.size();)
		{
			const auto count = words[offset] >> spv::WordCountShift;
			const auto op = static_cast<spv::Op>(words[offset] & spv::OpCodeMask);
			if (count == 0 || count > words.size() - offset)
				throw std::runtime_error("invalid SPIR-V instruction");
			const auto args = words.subspan(offset + 1, count - 1);
			switch (op)
			{
			case spv::Op::OpName:
			case spv::Op::OpMemberName:
				if (args.size() >= 2)
				{
					const size_t nameStart = op == spv::Op::OpMemberName ? 2 : 1;
					std::string name;
					bool terminated = false;
					for (const auto word : args.subspan(nameStart))
					{
						for (unsigned shift = 0; shift < 32; shift += 8)
						{
							const char letter = static_cast<char>((word >> shift) & 0xffu);
							if (!letter) { terminated = true; break; }
							name.push_back(letter);
						}
						if (terminated) break;
					}
					if (op == spv::Op::OpName) m_names.emplace(args[0], std::move(name));
					else m_memberNames.emplace(std::pair{args[0], args[1]}, std::move(name));
				}
				break;
			case spv::Op::OpEntryPoint:
				if (args.size() >= 3 && args[0] == static_cast<uint32_t>(model))
				{
					m_entry = args[1];
					size_t end = 2;
					for (; end < args.size(); ++end)
					{
						const uint32_t word = args[end];
						if ((word & 0xffu) == 0 || (word & 0xff00u) == 0 ||
						    (word & 0xff0000u) == 0 || (word & 0xff000000u) == 0)
							break;
					}
					if (end == args.size()) throw std::runtime_error("unterminated SPIR-V entry name");
					m_interfaces.assign(args.begin() + end + 1, args.end());
				}
				break;
			case spv::Op::OpExecutionMode:
			case spv::Op::OpExecutionModeId:
				if (args.size() == 5 && args[0] == m_entry &&
				    (args[1] == static_cast<uint32_t>(spv::ExecutionMode::LocalSize) ||
				     args[1] == static_cast<uint32_t>(spv::ExecutionMode::LocalSizeId)))
				{
					m_localSize = {args[2], args[3], args[4]};
					m_sizeUsesIds = op == spv::Op::OpExecutionModeId;
				}
				break;
			case spv::Op::OpTypeRuntimeArray:
			case spv::Op::OpTypeImage:
			case spv::Op::OpTypeSampledImage:
			case spv::Op::OpTypeSampler:
			case spv::Op::OpTypeBool:
			case spv::Op::OpTypeInt:
			case spv::Op::OpTypeFloat:
			case spv::Op::OpTypeVector:
			case spv::Op::OpTypeMatrix:
			case spv::Op::OpTypeArray:
			case spv::Op::OpTypeStruct:
			case spv::Op::OpTypePointer:
				m_types.emplace(args[0], Type{op, {args.begin() + 1, args.end()}});
				break;
			case spv::Op::OpConstant:
			case spv::Op::OpSpecConstant:
				m_constants.emplace(args[1], args[2]);
				break;
			case spv::Op::OpVariable:
				m_variables.emplace(args[1], std::pair{args[0], static_cast<spv::StorageClass>(args[2])});
				break;
			case spv::Op::OpDecorate:
				Decorate(m_decorations[args[0]], args.subspan(1));
				break;
			case spv::Op::OpMemberDecorate:
				Decorate(m_members[{args[0], args[1]}], args.subspan(2));
				break;
			default:
				break;
			}
			offset += count;
		}
	}

	std::array<uint32_t, 3> WorkgroupSize() const
	{
		auto size = m_localSize;
		if (m_sizeUsesIds)
			for (auto& dimension : size)
				dimension = m_constants.at(dimension);
		return size;
	}

	ShaderStruct BuiltInMetadata(spv::ExecutionModel model) const
	{
		ShaderStruct metadata;
		if (model == spv::ExecutionModel::GLCompute)
		{
			const auto size = WorkgroupSize();
			metadata.local_size_x = size[0];
			metadata.local_size_y = size[1];
			metadata.local_size_z = size[2];
		}
		for (const auto& [id, variable] : m_variables)
		{
			const auto [pointer, storage] = variable;
			const auto& decoration = Decorations(id);
			if (storage == spv::StorageClass::UniformConstant && decoration.binding)
			{
				auto typeId = m_types.at(pointer).operands.at(1);
				int count = 1;
				if (m_types.at(typeId).op == spv::Op::OpTypeArray)
				{
					count = static_cast<int>(m_constants.at(m_types.at(typeId).operands.at(1)));
					typeId = m_types.at(typeId).operands.at(0);
				}
				const auto& type = m_types.at(typeId);
				const bool sampler = type.op == spv::Op::OpTypeSampledImage;
				const auto& image = sampler ? m_types.at(type.operands.at(0)) : type;
				if (image.op != spv::Op::OpTypeImage)
					throw std::runtime_error("unsupported built-in uniform descriptor type");
				const auto dimension = static_cast<spv::Dim>(image.operands.at(1));
				std::string typeName = sampler ? "sampler" : "image";
				if (dimension == spv::Dim::Dim2D) typeName += "2D";
				else if (dimension == spv::Dim::Cube) typeName += "Cube";
				else throw std::runtime_error("unsupported built-in image dimension");
				if (image.operands.at(3)) typeName += "Array";
				const auto& sampledType = m_types.at(image.operands.at(0));
				if (sampledType.op == spv::Op::OpTypeInt)
					typeName.insert(0, sampledType.operands.at(1) ? "i" : "u");
				else if (sampledType.op != spv::Op::OpTypeFloat)
					throw std::runtime_error("unsupported built-in image scalar type");
				const auto name = m_names.find(id);
				if (name == m_names.end() || name->second.empty())
					throw std::runtime_error("built-in descriptor has no SPIR-V name");
				S_Uniform uniform{};
				uniform.name = name->second;
				uniform.type = ShaderStruct::ParseType(typeName);
				uniform.actualType = typeName;
				uniform.count = count;
				uniform.binding = static_cast<int>(*decoration.binding);
				if (decoration.nonReadable) uniform.qualifiers = "writeonly";
				else if (decoration.nonWritable) uniform.qualifiers = "readonly";
				if (!sampler)
				{
					const auto format = static_cast<spv::ImageFormat>(image.operands.at(6));
					if (format == spv::ImageFormat::Rgba16f) uniform.imageFormat = "rgba16f";
					else if (format == spv::ImageFormat::Rgba8) uniform.imageFormat = "rgba8";
					else if (format == spv::ImageFormat::R8) uniform.imageFormat = "r8";
					else if (format == spv::ImageFormat::Rgba32f) uniform.imageFormat = "rgba32f";
					else if (format != spv::ImageFormat::Unknown)
						throw std::runtime_error("unsupported built-in storage image format");
				}
				metadata.uniform_list.push_back(std::move(uniform));
			}
			else if (decoration.binding && (storage == spv::StorageClass::Uniform
			                               || storage == spv::StorageClass::StorageBuffer))
			{
				const auto typeId = m_types.at(pointer).operands.at(1);
				if (m_types.at(typeId).op != spv::Op::OpTypeStruct)
					throw std::runtime_error("built-in buffer descriptor is not a struct");
				const auto blockName = m_names.find(typeId);
				const auto variableName = m_names.find(id);
				S_StructDef block{static_cast<int>(*decoration.binding),
					blockName == m_names.end() ? std::string{} : blockName->second,
					{}, variableName == m_names.end() ? std::string{} : variableName->second};
				if (storage == spv::StorageClass::Uniform) metadata.ubuffer_list.push_back(std::move(block));
				else metadata.SB_list.push_back(std::move(block));
			}
			else if (storage == spv::StorageClass::PushConstant)
			{
				const auto typeId = m_types.at(pointer).operands.at(1);
				const auto& block = m_types.at(typeId);
				if (block.op != spv::Op::OpTypeStruct)
					throw std::runtime_error("built-in push constant is not a struct");
				for (uint32_t member = 0; member < block.operands.size(); ++member)
				{
					const auto decoration = m_members.find({typeId, member});
					if (decoration == m_members.end())
						throw std::runtime_error("built-in push constant member has no offset");
					const auto name = m_memberNames.find({typeId, member});
					const auto type = block.operands[member];
					metadata.push_constants.push_back({name == m_memberNames.end() ? std::string{} : name->second,
						decoration->second.offset, TypeSize(type, decoration->second), TypeName(type)});
				}
			}
			else if (model == spv::ExecutionModel::Fragment && storage == spv::StorageClass::Output
			         && decoration.location && !decoration.builtin)
			{
				const auto& type = m_types.at(m_types.at(pointer).operands.at(1));
				std::string typeName;
				if (type.op == spv::Op::OpTypeVector)
				{
					const auto& scalar = m_types.at(type.operands.at(0));
					typeName = scalar.op == spv::Op::OpTypeFloat ? "vec" :
					           scalar.op == spv::Op::OpTypeInt && scalar.operands.at(1) ? "ivec" : "uvec";
					typeName += std::to_string(type.operands.at(1));
				}
				else if (type.op == spv::Op::OpTypeFloat) typeName = "float";
				else if (type.op == spv::Op::OpTypeInt) typeName = type.operands.at(1) ? "int" : "uint";
				else throw std::runtime_error("unsupported built-in fragment output type");
				const auto name = m_names.find(id);
				if (name == m_names.end() || name->second.empty())
					throw std::runtime_error("built-in output has no SPIR-V name");
				metadata.pass_list.push_back({static_cast<int>(*decoration.location), name->second,
				                              ShaderStruct::ParseType(typeName), typeName});
			}
		}
		return metadata;
	}

	Interface Read(spv::StorageClass storage) const
	{
		Interface result;
		for (const auto id : m_interfaces)
		{
			const auto& [pointer, variableStorage] = m_variables.at(id);
			if (variableStorage != storage) continue;
			const auto found = m_decorations.find(id);
			const Decoration decoration = found == m_decorations.end() ? Decoration{} : found->second;
			Flatten(m_types.at(pointer).operands.at(1), decoration, result);
		}
		return result;
	}

	std::map<Binding, BufferLayout> Resources() const
	{
		std::map<Binding, BufferLayout> result;
		for (const auto& [id, variable] : m_variables)
		{
			const auto [pointer, storage] = variable;
			const auto& d = Decorations(id);
			if (!d.binding && storage != spv::StorageClass::PushConstant)
				continue;
			result.emplace(Binding{storage, d.descriptorSet, d.binding.value_or(0)},
			               Layout(m_types.at(pointer).operands.at(1)));
		}
		return result;
	}

	std::string CustomComputeProblem(const ShaderStruct& shader) const
	{
		if (!m_entry)
			return "compiled shader has no compute entry point";
		if (WorkgroupSize() != std::array<uint32_t, 3>{shader.local_size_x, shader.local_size_y, shader.local_size_z})
			return "edited workgroup size does not match compiled shader; compile the shader first";
		std::set<uint32_t> compiledBindings;
		for (const auto& [id, variable] : m_variables)
		{
			const auto [pointer, storage] = variable;
			const auto& decoration = Decorations(id);
			if (!decoration.binding && storage != spv::StorageClass::PushConstant)
				continue;
			if (!decoration.binding || decoration.descriptorSet != 0)
				return "custom compute supports only image descriptors and CameraUBO in set 0";
			if (!compiledBindings.insert(*decoration.binding).second)
				return "duplicate compiled custom compute binding";
			if (storage == spv::StorageClass::Uniform)
			{
				const auto block = std::ranges::find_if(shader.ubuffer_list, [&](const auto& value) {
					return value.binding == static_cast<int>(*decoration.binding);
				});
				if (block == shader.ubuffer_list.end() || !IsCustomComputeCameraBlock(*block))
					return "compiled uniform buffer has no matching CameraUBO declaration";
				const auto layout = Layout(m_types.at(pointer).operands.at(1));
				if (layout.type != spv::Op::OpTypeStruct || layout.members.size() != 2)
					return "CameraUBO must contain exactly two column-major mat4 members";
				for (size_t i = 0; i < layout.members.size(); ++i)
				{
					const auto& matrix = layout.members[i];
					if (matrix.type != spv::Op::OpTypeMatrix || matrix.operands != std::vector<uint32_t>{4}
					    || matrix.offset != i * 64 || matrix.matrixStride != 16 || matrix.rowMajor
					    || matrix.members.size() != 1)
						return "CameraUBO matrix layout must match std140 column-major mat4 at offsets 0 and 64";
					const auto& column = matrix.members.front();
					if (column.type != spv::Op::OpTypeVector || column.operands != std::vector<uint32_t>{4}
					    || column.members.size() != 1 || column.members[0].type != spv::Op::OpTypeFloat
					    || column.members[0].operands != std::vector<uint32_t>{32})
						return "CameraUBO matrices must contain 32-bit floats";
				}
				continue;
			}
			if (storage != spv::StorageClass::UniformConstant)
				return "custom compute supports only image descriptors and CameraUBO in set 0";
			const auto uniform = std::ranges::find_if(shader.uniform_list, [&](const S_Uniform& value) {
				return value.binding >= 0 && static_cast<uint32_t>(value.binding) == *decoration.binding;
			});
			if (uniform == shader.uniform_list.end())
				return "compiled descriptor has no matching shader port; compile the shader first";
			const auto type = uniform->actualType.empty() ? ShaderStruct::ParseType(uniform->type) : uniform->actualType;
			auto layout = Layout(m_types.at(pointer).operands.at(1));
			const bool sampled = type == "sampler2D";
			if (sampled)
			{
				if (layout.type != spv::Op::OpTypeSampledImage || layout.members.size() != 1)
					return "compiled input is not a non-array sampler2D";
				auto imageType = layout.members.front();
				layout = std::move(imageType);
			}
			else if (type != "image2D" || !decoration.nonReadable || decoration.nonWritable)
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

private:
	std::string TypeName(uint32_t id) const
	{
		const auto& type = m_types.at(id);
		if (type.op == spv::Op::OpTypeFloat) return type.operands.at(0) == 64 ? "double" : "float";
		if (type.op == spv::Op::OpTypeInt) return type.operands.at(1) ? "int" : "uint";
		if (type.op == spv::Op::OpTypeBool) return "bool";
		if (type.op == spv::Op::OpTypeVector)
		{
			const auto base = TypeName(type.operands.at(0));
			return (base == "float" ? "vec" : base == "int" ? "ivec" : "uvec")
				+ std::to_string(type.operands.at(1));
		}
		if (type.op == spv::Op::OpTypeMatrix)
		{
			const auto columns = type.operands.at(1);
			const auto rows = m_types.at(type.operands.at(0)).operands.at(1);
			return "mat" + std::to_string(columns)
				+ (rows == columns ? std::string{} : "x" + std::to_string(rows));
		}
		throw std::runtime_error("unsupported built-in push constant member type");
	}

	uint32_t TypeSize(uint32_t id, const Decoration& decoration) const
	{
		const auto& type = m_types.at(id);
		if (type.op == spv::Op::OpTypeBool) return 4;
		if (type.op == spv::Op::OpTypeFloat || type.op == spv::Op::OpTypeInt)
			return type.operands.at(0) / 8;
		if (type.op == spv::Op::OpTypeVector)
			return TypeSize(type.operands.at(0), {}) * type.operands.at(1);
		if (type.op == spv::Op::OpTypeMatrix)
			return (decoration.matrixStride ? decoration.matrixStride : TypeSize(type.operands.at(0), {}))
				* (decoration.rowMajor ? m_types.at(type.operands.at(0)).operands.at(1) : type.operands.at(1));
		if (type.op == spv::Op::OpTypeArray)
			return Decorations(id).arrayStride * m_constants.at(type.operands.at(1));
		if (type.op == spv::Op::OpTypeStruct)
		{
			uint32_t size = 0;
			for (uint32_t member = 0; member < type.operands.size(); ++member)
			{
				const auto& layout = m_members.at({id, member});
				size = std::max(size, layout.offset + TypeSize(type.operands[member], layout));
			}
			return size;
		}
		throw std::runtime_error("unsupported built-in push constant member size");
	}

	const Decoration& Decorations(uint32_t id) const
	{
		static const Decoration empty;
		const auto it = m_decorations.find(id);
		return it == m_decorations.end() ? empty : it->second;
	}

	BufferLayout Layout(uint32_t id) const
	{
		const auto& [type, args] = m_types.at(id);
		BufferLayout layout{type, {}, {}};
		layout.arrayStride = Decorations(id).arrayStride;
		if (type == spv::Op::OpTypeStruct)
		{
			for (uint32_t i = 0; i < args.size(); ++i)
			{
				auto member = Layout(args[i]);
				const auto it = m_members.find({id, i});
				if (it != m_members.end())
				{
					member.offset = it->second.offset;
					member.matrixStride = it->second.matrixStride;
					member.rowMajor = it->second.rowMajor;
				}
				layout.members.push_back(std::move(member));
			}
		}
		else if (type == spv::Op::OpTypeArray || type == spv::Op::OpTypeRuntimeArray ||
		         type == spv::Op::OpTypeMatrix || type == spv::Op::OpTypeVector ||
		         type == spv::Op::OpTypeImage || type == spv::Op::OpTypeSampledImage)
		{
			layout.members.push_back(Layout(args.at(0)));
			layout.operands.assign(args.begin() + 1, args.end());
			if (type == spv::Op::OpTypeArray)
				layout.operands[0] = m_constants.at(args[1]);
		}
		else
			layout.operands = args;
		return layout;
	}

	static void Decorate(Decoration& result, std::span<const uint32_t> args)
	{
		switch (static_cast<spv::Decoration>(args[0]))
		{
		case spv::Decoration::Binding: result.binding = args[1]; break;
		case spv::Decoration::DescriptorSet: result.descriptorSet = args[1]; break;
		case spv::Decoration::Offset: result.offset = args[1]; break;
		case spv::Decoration::ArrayStride: result.arrayStride = args[1]; break;
		case spv::Decoration::MatrixStride: result.matrixStride = args[1]; break;
		case spv::Decoration::RowMajor: result.rowMajor = true; break;
		case spv::Decoration::Location: result.location = args[1]; break;
		case spv::Decoration::Component: result.component = args[1]; break;
		case spv::Decoration::BuiltIn: result.builtin = true; break;
		case spv::Decoration::NonReadable: result.nonReadable = true; break;
		case spv::Decoration::NonWritable: result.nonWritable = true; break;
		default: break;
		}
	}

	uint32_t Flatten(uint32_t id, Decoration decoration, Interface& result) const
	{
		if (decoration.builtin) return 0;
		const auto& type = m_types.at(id);
		const auto& args = type.operands;
		if (type.op == spv::Op::OpTypeStruct)
		{
			uint32_t consumed = 0;
			for (uint32_t member = 0; member < args.size(); ++member)
			{
				auto memberDecoration = decoration;
				if (memberDecoration.location) *memberDecoration.location += consumed;
				const auto found = m_members.find({id, member});
				if (found != m_members.end())
				{
					if (found->second.location) memberDecoration.location = found->second.location;
					memberDecoration.component = found->second.component;
					memberDecoration.builtin = found->second.builtin;
				}
				consumed += Flatten(args[member], memberDecoration, result);
			}
			return consumed;
		}
		if (!decoration.location)
			throw std::runtime_error("user stage interface has no location");
		if (type.op == spv::Op::OpTypeArray || type.op == spv::Op::OpTypeMatrix)
		{
			const auto count = type.op == spv::Op::OpTypeArray ? m_constants.at(args[1]) : args[1];
			uint32_t consumed = 0;
			for (uint32_t element = 0; element < count; ++element)
			{
				auto elementDecoration = decoration;
				*elementDecoration.location += consumed;
				consumed += Flatten(args[0], elementDecoration, result);
			}
			return consumed;
		}
		const auto& scalar = type.op == spv::Op::OpTypeVector ? m_types.at(args[0]) : type;
		if (scalar.op != spv::Op::OpTypeFloat && scalar.op != spv::Op::OpTypeInt)
			throw std::runtime_error("unsupported stage interface scalar type");
		const uint32_t components = type.op == spv::Op::OpTypeVector ? args[1] : 1;
		const uint32_t scalarSlots = scalar.operands.at(0) == 64 ? 2 : 1;
		for (uint32_t component = 0; component < components * scalarSlots; ++component)
		{
			const auto slot = decoration.component + component;
			const Slot key{*decoration.location + slot / 4, slot % 4};
			if (!result.emplace(key, std::pair{scalar.op, scalar.operands}).second)
				throw std::runtime_error("overlapping stage interface locations");
		}
		return (decoration.component + components * scalarSlots + 3) / 4;
	}

	std::map<uint32_t, Type> m_types;
	std::map<uint32_t, std::string> m_names;
	std::map<std::pair<uint32_t, uint32_t>, std::string> m_memberNames;
	std::map<uint32_t, uint32_t> m_constants;
	std::map<uint32_t, std::pair<uint32_t, spv::StorageClass>> m_variables;
	std::map<uint32_t, Decoration> m_decorations;
	std::map<std::pair<uint32_t, uint32_t>, Decoration> m_members;
	std::vector<uint32_t> m_interfaces;
	uint32_t m_entry = 0;
	std::array<uint32_t, 3> m_localSize{};
	bool m_sizeUsesIds = false;
};

} // namespace

ShaderStruct ReflectBuiltInShaderInterface(std::span<const uint32_t> words, ShaderType stage)
{
	const auto model = stage == ShaderType::COMPUTE ? spv::ExecutionModel::GLCompute :
	                   stage == ShaderType::VERTEX ? spv::ExecutionModel::Vertex : spv::ExecutionModel::Fragment;
	return StageInterface(words, model).BuiltInMetadata(model);
}

std::string CustomComputeShaderInterfaceProblem(const ShaderUnit& stage)
{
	try
	{
		return StageInterface(stage.spv, spv::ExecutionModel::GLCompute).CustomComputeProblem(stage.parsed);
	}
	catch (const std::exception& failure)
	{
		return std::string("Cannot reflect custom compute interface: ") + failure.what();
	}
}

std::string PassShaderInterfaceProblem(const ShaderUnit& expected, const ShaderUnit& selected, ShaderType stage)
{
	return PassShaderInterfaceProblem(expected.parsed, expected.spv, selected.parsed, selected.spv, stage);
}

std::string PassShaderInterfaceProblem(const ShaderStruct& a, std::span<const uint32_t> expectedSpv,
                                       const ShaderStruct& b, std::span<const uint32_t> selectedSpv,
                                       ShaderType stage)
{
	if (std::tie(a.local_size_x, a.local_size_y, a.local_size_z) != std::tie(b.local_size_x, b.local_size_y, b.local_size_z))
		return "compute workgroup size differs from the pass dispatch";
	// Keep the whole declared descriptor layout even when the compiler optimizes
	// away an unused image. Socket names may change without changing its binding.
	auto sameUniform = [](const S_Uniform& x, const S_Uniform& y)
	{
		return std::tie(x.binding, x.type, x.actualType, x.count, x.imageFormat, x.qualifiers) ==
		       std::tie(y.binding, y.type, y.actualType, y.count, y.imageFormat, y.qualifiers);
	};
	if (!std::is_permutation(a.uniform_list.begin(), a.uniform_list.end(), b.uniform_list.begin(), b.uniform_list.end(), sameUniform) ||
	    (!a.ast.tree.empty() && (a.ubuffer_list != b.ubuffer_list || a.SB_list != b.SB_list)))
		return "descriptor contract differs from the pass";
	if (!a.ast.tree.empty() && a.push_constants != b.push_constants)
		return "push-constant contract differs from the pass";

	const auto model = stage == ShaderType::COMPUTE ? spv::ExecutionModel::GLCompute :
	                   stage == ShaderType::VERTEX ? spv::ExecutionModel::Vertex : spv::ExecutionModel::Fragment;
	const StageInterface original(expectedSpv, model), edited(selectedSpv, model);
	if (stage == ShaderType::COMPUTE && original.WorkgroupSize() != edited.WorkgroupSize())
		return "compiled workgroup size differs from the pass dispatch";
	const auto bindings = original.Resources();
	for (const auto& [binding, layout] : edited.Resources())
	{
		const auto found = bindings.find(binding);
		if (found == bindings.end() || found->second != layout)
			return "incompatible descriptor or push-constant layout at binding " + std::to_string(std::get<2>(binding));
	}
	if (stage == ShaderType::VERTEX && original.Read(spv::StorageClass::Input) != edited.Read(spv::StorageClass::Input))
		return "vertex attributes differ from the pass";
	if (stage == ShaderType::FRAGMENT && original.Read(spv::StorageClass::Output) != edited.Read(spv::StorageClass::Output))
		return "fragment outputs differ from the pass";
	return {};
}

bool ValidateRenderShaderInterface(std::span<const uint32_t> vertex,
                                  std::span<const uint32_t> fragment,
                                  std::string& error)
{
	error.clear();
	try
	{
		const auto outputs = StageInterface(vertex, spv::ExecutionModel::Vertex).Read(spv::StorageClass::Output);
		const auto inputs = StageInterface(fragment, spv::ExecutionModel::Fragment).Read(spv::StorageClass::Input);
		for (const auto& [slot, type] : inputs)
		{
			const auto found = outputs.find(slot);
			if (found == outputs.end() || found->second != type)
			{
				error = "Fragment input at location " + std::to_string(slot.first)
					+ ", component " + std::to_string(slot.second) + " has no compatible vertex output";
				return false;
			}
		}
		return true;
	}
	catch (const std::exception& exception)
	{
		error = std::string("Cannot reflect shader interface: ") + exception.what();
		return false;
	}
}

} // namespace neurus
