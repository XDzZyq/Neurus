#pragma once

#include <cstdint>
#include <string_view>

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
	std::string_view editError;
	/// True when advancing from the immediately preceding revision only moved nodes.
	bool layoutOnly = false;
};

} // namespace neurus
