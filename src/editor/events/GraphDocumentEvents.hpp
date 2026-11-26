#pragma once

#include "asset/data/render_graph/GraphEndpoint.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace neurus {

/// Materialize the built-in graph displayed when the user requested an editable copy.
struct GraphDocumentCreateRequested
{
	std::uint64_t projectEpoch;
};

/// Identity of the graph that supplied the gesture's node names and sockets.
struct GraphDocumentTarget
{
	std::uint64_t projectEpoch;
	int graphUid;
	std::uint64_t revision;
};

struct GraphNodePosition
{
	std::string node;
	float x, y;
};

struct GraphDocumentLayoutRequested
{
	GraphDocumentTarget target;
	std::vector<GraphNodePosition> positions;
};

/// An empty destination node names a scene output. A missing source disconnects it.
struct GraphDocumentConnectionRequested
{
	GraphDocumentTarget target;
	GraphEndpoint destination;
	std::optional<GraphEndpoint> source;
};

} // namespace neurus
