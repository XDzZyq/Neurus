#pragma once

#include "asset/data/render_graph/CPUPorts.hpp"

#include <string_view>

namespace neurus {

struct ShaderResource;

/// Descriptor category supplied by a graph data source.
enum class DataResourceStorage { UniformBuffer };

/// Shader-visible ABI of a resource supplied by a data node.
struct DataResourceInfo
{
	std::string_view type;
	DataResourceStorage storage;
	std::span<const std::string_view> memberTypes;
};

inline constexpr std::string_view kCameraMemberTypes[] = {"mat4", "mat4"};
inline constexpr DataResourceInfo kDataResources[] = {
	{"CameraUBO", DataResourceStorage::UniformBuffer, kCameraMemberTypes},
};

inline const DataResourceInfo* FindDataResource(std::string_view type)
{
	for (const auto& resource : kDataResources)
		if (resource.type == type)
			return &resource;
	return nullptr;
}

/// True for a shader input whose descriptor is supplied by a data node.
inline bool IsDataResourceInput(const CPUPort& port)
{
	return port.direction == PortDirection::Input && FindDataResource(port.type);
}

/// Checks the declaration's resource type and member types; member labels do not define the ABI.
bool IsDataResourceBlock(const S_StructDef& block);

/// Checks the compiled resource against its catalog ABI, including descriptor set and matrix layout.
std::string DataResourceLayoutProblem(const DataResourceInfo& info, const ShaderResource& resource);

/// Data sources expose typed resources without shaders or executable passes.
struct DataKindInfo
{
	std::string_view name;
	CPUPorts ports;
};

inline const DataKindInfo kDataKinds[] = {
	{"Camera", {"Camera", {{"camera", PortDirection::Output, "CameraUBO", 0, 0,
		GraphOutputTag{GraphFormat::None, GraphUsage::Logical}}}}},
};

inline const DataKindInfo* FindDataKind(std::string_view name)
{
	for (const auto& kind : kDataKinds)
		if (kind.name == name)
			return &kind;
	return nullptr;
}

} // namespace neurus
