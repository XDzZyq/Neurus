#pragma once

#include "asset/data/render_graph/GraphEndpoint.hpp"
#include "asset/data/render_graph/GraphOutputTag.hpp"
#include "asset/data/render_graph/CPUPorts.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace neurus::project { struct RenderGraphNodeRecord; struct PreparedPassTemplate; struct PreparedGraphTemplate; }

namespace neurus {

struct CPUGraphDiagnostic;

namespace editor::intent {

// UI requests are queued. They own their arguments and identify the document
// the user saw, since a project can change before the Editor drains its queue.
struct CreateGraphDocument
{
	std::uint64_t projectEpoch;
};

} // namespace editor::intent

struct GraphDocumentTarget
{
	std::uint64_t projectEpoch;
	int graphUid;
	std::uint64_t revision;
};

namespace editor::intent {

/// Adds a custom compute node. A zero graph UID addresses the unmaterialized default.
struct AddGraphDocumentNode
{
	GraphDocumentTarget target;
	float x, y;
};

/// Instantiates an installed pass contribution into the captured document.
struct AddGraphDocumentTemplate
{
	GraphDocumentTarget target;
	std::string qualifiedId;
	std::string id;
	std::uint64_t catalogGeneration = 0;
	float x = 0, y = 0;
	std::string* createdId = nullptr;
	std::string* error = nullptr;
};

/// Replaces the authored graph content while retaining its document identity.
struct ApplyGraphDocumentTemplate
{
	GraphDocumentTarget target;
	std::string qualifiedId;
	std::uint64_t catalogGeneration = 0;
	std::string* error = nullptr;
};

/// A package or catalog failure before a template reaches Editor.
struct ReportGraphTemplateError
{
	GraphDocumentTarget target;
	std::string message;
};

/// Prepared data from Application's immutable catalog, ready for Editor pool admission.
struct AddPreparedPassTemplate
{
	GraphDocumentTarget target;
	std::shared_ptr<const project::PreparedPassTemplate> prepared;
	std::string id;
	float x = 0, y = 0;
	std::string* createdId = nullptr;
	std::string* error = nullptr;
};

struct ApplyPreparedGraphTemplate
{
	GraphDocumentTarget target;
	std::shared_ptr<const project::PreparedGraphTemplate> prepared;
	std::string* error = nullptr;
};

struct SelectGraphDocumentNode
{
	GraphDocumentTarget target;
	std::string node; // Empty clears graph selection.
};

} // namespace editor::intent

namespace editor::event {

struct GraphNodeSelectionRequested
{
	int graphUid;
	std::string node;
};

} // namespace editor::event

namespace editor::intent {

struct MoveGraphDocumentNode
{
	GraphDocumentTarget target;
	std::string node;
	float x, y;
};

struct ResizeGraphDocumentNode
{
	GraphDocumentTarget target;
	std::string node;
	float width, x;
};

} // namespace editor::intent

/// No direction addresses the node caption; otherwise port names a socket.
struct GraphAliasTarget
{
	std::string node;
	std::optional<PortDirection> direction;
	std::string port;

	template<class Archive> void serialize(Archive& ar) { ar(node, direction, port); }
};

namespace editor::intent {

struct SetGraphDocumentAlias
{
	GraphDocumentTarget target;
	GraphAliasTarget item;
	std::string alias; // Empty restores the original name.
};

} // namespace editor::intent

namespace editor::event {

struct GraphAliasSetRequested
{
	int graphUid;
	GraphAliasTarget item;
	std::string alias;
};

} // namespace editor::event

namespace editor::intent {

/// An empty destination node names a scene output. A missing source disconnects it.
struct SetGraphDocumentConnection
{
	GraphDocumentTarget target;
	GraphEndpoint destination;
	std::optional<GraphEndpoint> source;
};

} // namespace editor::intent

namespace editor::event {

/// Reply slots and edit payloads are borrowed for synchronous dispatch. A
/// controller writes a failure to error when supplied and throws otherwise.
struct GraphFlushRequested
{
	std::vector<CPUGraphDiagnostic>* diagnostics = nullptr;
	std::string* error = nullptr;
};

/// Validate the completed document and publish its changed resources once.
struct GraphCommitRequested
{
	bool topologyChanged = false;
	std::set<int> shaderUids;
	/// Interactive topology edits can repair an incompatible custom shader draft.
	bool allowCustomShaderDrafts = false;
};

} // namespace editor::event

namespace editor::intent {

struct AddRenderGraphNode
{
	std::string kind, id;
	std::string* createdId;
	std::string* error = nullptr;
	std::optional<std::pair<float, float>> position;
};
struct RemoveRenderGraphNode
{
	std::string node;
	std::string* error = nullptr;
};
struct RenameRenderGraphNode
{
	std::string node, name;
	std::string* error = nullptr;
};
struct ConnectRenderGraph
{
	GraphEndpoint source, destination;
	std::string* error = nullptr;
};
struct DisconnectRenderGraph
{
	GraphEndpoint destination;
	std::string* error = nullptr;
};
struct SetRenderGraphTag
{
	GraphEndpoint output;
	GraphOutputTag tag;
	std::string* error = nullptr;
};
struct SetRenderGraphShader
{
	std::string node;
	std::optional<int> uid;
	std::string* error = nullptr;
};
struct CreateRenderGraphShader
{
	std::string node;
	int* uid;
	std::string* error = nullptr;
};

} // namespace editor::intent

namespace editor::event {
/// Releases a newly allocated resource if its creating edit fails to commit.
struct GraphCreationDiscardRequested { int uid; };

} // namespace editor::event

namespace editor::intent {

/// @brief Materializes the effective default graph as a project resource.
struct CreateRenderGraph { std::string* error = nullptr; };

} // namespace editor::intent

namespace editor::event {

/**
 * @brief Adds or removes the authored graph from the project.
 *
 * The graph remains pooled while the project uses its default.
 */
struct GraphMembershipSetRequested
{
	int uid;
	bool present;
};

// Absolute CPU mutations shared by live requests and history replay.
// Reference fields are borrowed only for synchronous dispatch.
struct GraphNodePositionSetRequested
{
	int graphUid;
	std::string node;
	float x, y;
};

struct GraphNodeWidthSetRequested
{
	int graphUid;
	std::string node;
	float width, x;
};

struct GraphNodeMembershipSetRequested
{
	int graphUid;
	const project::RenderGraphNodeRecord& node;
	std::size_t index;
	bool present;
	bool selected = false;
	bool active = false;
};

/// Restores/removes one disconnected socket while retaining its document identity.
struct GraphSocketMembershipSetRequested
{
	int graphUid;
	std::string node;
	CPUPort port;
	std::size_t index;
	bool present;
};

struct GraphNodeRenameRequested
{
	int graphUid;
	const std::string& from;
	const std::string& to;
};

struct GraphProducerSetRequested
{
	int graphUid;
	const GraphEndpoint& destination;
	std::optional<GraphEndpoint> before, after;
};

struct GraphOutputTagSetRequested
{
	int graphUid;
	const GraphEndpoint& output;
	const std::optional<GraphOutputTag>& tag;
};

// A shader assignment owns only the socket declarations it changes, not graph topology.
struct GraphShaderSockets
{
	std::vector<CPUPort> inputs, outputs;
};

struct GraphNodeShaderSetRequested
{
	int graphUid;
	const std::string& node;
	int shaderUid;
	const GraphShaderSockets* sockets = nullptr;
};

} // namespace editor::event

} // namespace neurus
