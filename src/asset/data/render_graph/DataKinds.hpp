#pragma once

#include "asset/data/render_graph/CPUPorts.hpp"

#include <string_view>

namespace neurus {

/// Data sources expose typed resources without shaders or executable passes.
struct DataKindInfo
{
	std::string_view name;
	CPUPorts ports;
};

inline const DataKindInfo kDataKinds[] = {
	{"Camera", {"Camera", {{"camera", PortDirection::Output, "CameraUBO", 0, 0,
		GraphOutputTag{GraphFormat::None, GraphUsage::Logical}}}}},
	{"Environment", {"Environment", {
		{"irradiance", PortDirection::Output, "samplerCube", 0, 0,
		 GraphOutputTag{GraphFormat::None, GraphUsage::Logical}},
		{"prefiltered", PortDirection::Output, "samplerCube", 0, 0,
		 GraphOutputTag{GraphFormat::None, GraphUsage::Logical}},
	}}},
	{"AreaLightLUT", {"AreaLightLUT", {
		{"ltc1", PortDirection::Output, "sampler2D", 0, 0,
		 GraphOutputTag{GraphFormat::None, GraphUsage::Logical}},
		{"ltc2", PortDirection::Output, "sampler2D", 0, 0,
		 GraphOutputTag{GraphFormat::None, GraphUsage::Logical}},
	}}},
	{"LightingData", {"LightingData", {
		{"pointLights", PortDirection::Output, "StorageBuffer", 0, 0,
		 GraphOutputTag{GraphFormat::None, GraphUsage::Logical}},
		{"sunLights", PortDirection::Output, "StorageBuffer", 0, 0,
		 GraphOutputTag{GraphFormat::None, GraphUsage::Logical}},
		{"spotLights", PortDirection::Output, "StorageBuffer", 0, 0,
		 GraphOutputTag{GraphFormat::None, GraphUsage::Logical}},
		{"areaLights", PortDirection::Output, "StorageBuffer", 0, 0,
		 GraphOutputTag{GraphFormat::None, GraphUsage::Logical}},
	}}},
};

inline const DataKindInfo* FindDataKind(std::string_view name)
{
	for (const auto& kind : kDataKinds)
		if (kind.name == name)
			return &kind;
	return nullptr;
}

} // namespace neurus
