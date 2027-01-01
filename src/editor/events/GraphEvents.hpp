#pragma once

#include "asset/data/render_graph/GraphEndpoint.hpp"
#include "asset/data/render_graph/GraphOutputTag.hpp"
#include "asset/data/render_graph/CPUPorts.hpp"
#include "asset/data/shader/ShaderStage.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace neurus::project { struct RenderGraphNodeRecord; struct RenderGraphRecord; }

namespace neurus {

struct CPUGraphDiagnostic;
struct GraphSelectionState;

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

/// Adds a node of the requested kind. A zero graph UID addresses the unmaterialized default.
struct AddGraphDocumentNode
{
	GraphDocumentTarget target;
	float x, y;
	std::string kind = "CustomComputePass";
};

/// Appends an installed typed node export into the captured document.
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

struct SelectGraphDocumentNode
{
	GraphDocumentTarget target;
	std::string node; // Empty clears graph selection.
};

} // namespace editor::intent

namespace editor::event {

/// Synchronous handoff of an imported template after its temporary graph has
/// relinquished its definitions. The caller owns the imported closure and scope.
struct GraphTemplateReplaceRequested
{
	const project::RenderGraphRecord& record;
	const std::vector<int>& importedUids;
	const GraphSelectionState& originalSelection;
	std::string* error;
};

struct GraphTemplateSelectionCaptureRequested { GraphSelectionState& selection; };
struct GraphTemplateNodeSelectionRequested
{
	int nodeUid;
	const GraphSelectionState& originalSelection;
	std::string* error;
};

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
	int nodeUid = 0;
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

/// Explicit compilation only. Reads and topology edits use the CPU sockets.
struct GraphFlushRequested
{
	int shaderUid = -1;
	ShaderType stage{};
	std::string* error = nullptr;
};

/// A replacement source supersedes automatic structure compilation for this stage.
struct ShaderSourceReplaced { int shaderUid; ShaderType stage; };

/// Facts emitted only after successful document mutation, including replay.
struct GraphDocumentChanged {};
struct GraphResourceCreated { int uid; };
struct ShaderArtifactChanged { int uid; bool portsChanged = false; };
/// Emitted after a node shader assignment or its history replay succeeded.
struct GraphShaderAssigned { int shaderUid; };

} // namespace editor::event

namespace editor::intent {

/// Validate compiled drafts and request publication at the successful scope boundary.
/// Diagnostics are returned without rejecting the script, so it can repair the draft.
struct PublishRenderGraph
{
	std::vector<CPUGraphDiagnostic>* diagnostics;
	std::string* error = nullptr;
};

struct AddRenderGraphNode
{
	std::string kind, id;
	std::string* createdId;
	std::string* error = nullptr;
	std::optional<std::pair<float, float>> position;
};
/// Copies an authored node into a new independent definition. The shader is
/// shared unless deepCopyShader is requested; connections are not copied.
struct DuplicateRenderGraphNode
{
	std::string node, name;
	bool deepCopyShader = false;
	std::string* createdId = nullptr;
	std::string* error = nullptr;
};
/// Adds a saved node with its exact sockets, layout, aliases and shader identity.
/// The record is borrowed for synchronous Editor dispatch only.
struct AddRenderGraphNodeRecord
{
	const project::RenderGraphNodeRecord& node;
	bool selected = false;
	bool active = false;
	std::string* error = nullptr;
	std::vector<int> createdUids; ///< Entire import closure owned by this addition.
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
	int nodeUid = 0;
};

struct GraphNodeWidthSetRequested
{
	int graphUid;
	std::string node;
	float width, x;
	int nodeUid = 0;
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
	int nodeUid = 0;
};

struct GraphNodeRenameRequested
{
	int graphUid;
	const std::string& from;
	const std::string& to;
	int nodeUid = 0;
};

struct GraphProducerSetRequested
{
	int graphUid;
	const GraphEndpoint& destination;
	std::optional<GraphEndpoint> before, after;
	int destinationUid = 0, beforeUid = 0, afterUid = 0;
};

struct GraphOutputTagSetRequested
{
	int graphUid;
	const GraphEndpoint& output;
	const std::optional<GraphOutputTag>& tag;
	int nodeUid = 0;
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
	int nodeUid = 0;
};

} // namespace editor::event

} // namespace neurus
