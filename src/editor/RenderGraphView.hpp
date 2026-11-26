#pragma once

#include <cstdint>

namespace neurus {

class RenderGraphData;
class IPassShaderCatalog;

/// Borrowed for one main-thread refresh. A null graph selects the creation prompt.
struct RenderGraphView
{
	const RenderGraphData* graph = nullptr;
	std::uint64_t projectEpoch = 0;
	std::uint64_t revision = 0;
	const IPassShaderCatalog* catalog = nullptr;
};

} // namespace neurus
