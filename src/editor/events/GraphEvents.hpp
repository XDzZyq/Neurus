#pragma once

#include "asset/data/render_graph/GraphEndpoint.hpp"
#include "asset/data/render_graph/GraphOutputTag.hpp"
#include "asset/data/render_graph/CPUPorts.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace neurus::project { struct RenderGraphNodeRecord; }

namespace neurus {

struct CPUGraphDiagnostic;

// UI requests are queued. They own their arguments and identify the document
// the user saw, since a project can change before the Editor drains its queue.
struct GraphDocumentCreateRequested
{
	std::uint64_t projectEpoch;
};

struct GraphDocumentTarget
{
	std::uint64_t projectEpoch;
	int graphUid;
	std::uint64_t revision;
};

struct GraphDocumentSelectionRequested
{
	GraphDocumentTarget target;
	std::string node; // Empty clears graph selection.
};

struct GraphNodeSelected
{
	int graphUid;
	std::string node;
};

struct RenderGraphNodeMoveRequested
{
	GraphDocumentTarget target;
	std::string node;
	float x, y;
};

/// No direction addresses the node caption; otherwise port names a socket.
struct GraphAliasTarget
{
	std::string node;
	std::optional<PortDirection> direction;
	std::string port;

	template<class Archive> void serialize(Archive& ar) { ar(node, direction, port); }
};

struct GraphDocumentAliasRequested
{
	GraphDocumentTarget target;
	GraphAliasTarget item;
	std::string alias; // Empty restores the original name.
};

struct GraphAliasChanged
{
	int graphUid;
	GraphAliasTarget item;
	std::string alias;
};

/// An empty destination node names a scene output. A missing source disconnects it.
struct GraphDocumentConnectionRequested
{
	GraphDocumentTarget target;
	GraphEndpoint destination;
	std::optional<GraphEndpoint> source;
};

/// Reply slots and edit payloads are borrowed for synchronous dispatch. A
/// controller writes a failure to error when supplied and throws otherwise.
struct RenderGraphFlushRequested
{
	std::vector<CPUGraphDiagnostic>* diagnostics = nullptr;
	std::string* error = nullptr;
};

/// Validate the completed document and publish its changed resources once.
struct RenderGraphCommitRequested
{
	bool topologyChanged = false;
	std::set<int> shaderUids;
};

struct RenderGraphAddRequested
{
	std::string kind, id;
	std::string* createdId;
	std::string* error = nullptr;
};
struct RenderGraphRemoveRequested
{
	std::string node;
	std::string* error = nullptr;
};
struct RenderGraphRenameRequested
{
	std::string node, name;
	std::string* error = nullptr;
};
struct RenderGraphConnectRequested
{
	GraphEndpoint source, destination;
	std::string* error = nullptr;
};
struct RenderGraphDisconnectRequested
{
	GraphEndpoint destination;
	std::string* error = nullptr;
};
struct RenderGraphTagRequested
{
	GraphEndpoint output;
	GraphOutputTag tag;
	std::string* error = nullptr;
};
struct RenderGraphShaderRequested
{
	std::string node;
	std::optional<int> uid;
	std::string* error = nullptr;
};
struct RenderGraphCreateShaderRequested
{
	std::string node;
	int* uid;
	std::string* error = nullptr;
};
/// Releases a newly allocated resource if its creating edit fails to commit.
struct GraphCreationDiscarded { int uid; };

/// @brief Materializes the effective default graph as a project resource.
struct RenderGraphCreateRequested { std::string* error = nullptr; };

/**
 * @brief Adds or removes the authored graph from the project.
 *
 * The graph remains pooled while the project uses its default.
 */
struct RenderGraphMembershipChanged
{
	int uid;
	bool present;
};

// Absolute CPU mutations shared by live requests and history replay.
// Reference fields are borrowed only for synchronous dispatch.
struct GraphNodePositionChanged
{
	int graphUid;
	std::string node;
	float x, y;
};

struct GraphNodeMembershipChanged
{
	int graphUid;
	const project::RenderGraphNodeRecord& node;
	std::size_t index;
	bool present;
	bool selected = false;
	bool active = false;
};

struct GraphNodeRenamed
{
	int graphUid;
	const std::string& from;
	const std::string& to;
};

struct GraphProducerChanged
{
	int graphUid;
	const GraphEndpoint& destination;
	std::optional<GraphEndpoint> before, after;
};

struct GraphOutputTagChanged
{
	int graphUid;
	const GraphEndpoint& output;
	const std::optional<GraphOutputTag>& tag;
};

struct GraphNodeShaderChanged
{
	int graphUid;
	const std::string& node;
	int shaderUid;
};

} // namespace neurus
