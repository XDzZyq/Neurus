#pragma once

#include "core/Graph.hpp"

namespace neurus {

struct ShaderGraphSocket
{
	std::size_t operand = 0;
	std::string role;
	bool expression = false;
};

struct ShaderGraphNode
{
	std::string id, parent, kind, label, source, function;
	bool expression = false;
};

/// Immutable document snapshots own this typed syntax graph.
class ShaderGraph : public Graph<ShaderGraphSocket, ShaderGraphNode> {};

} // namespace neurus
