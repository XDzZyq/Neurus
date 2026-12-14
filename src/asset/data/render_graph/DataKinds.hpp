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
};

inline const DataKindInfo* FindDataKind(std::string_view name)
{
	for (const auto& kind : kDataKinds)
		if (kind.name == name)
			return &kind;
	return nullptr;
}

} // namespace neurus
