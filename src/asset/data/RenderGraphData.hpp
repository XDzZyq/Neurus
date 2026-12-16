/**
 * @file RenderGraphData.hpp
 * @brief CPU scene graph used for project resources, built-in defaults and publication.
 */
#pragma once

#include "asset/data/render_graph/GraphEndpoint.hpp"
#include "asset/data/render_graph/CPUPorts.hpp"
#include "asset/data/render_graph/RenderGraphRecord.hpp"
#include "core/Graph.hpp"
#include "core/Selections.hpp"
#include "core/UID.hpp"

#include <cereal/types/base_class.hpp>

#include <array>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>
#include <variant>

namespace neurus {

inline constexpr std::array<std::string_view, 3> kSceneOutputNames = {"color", "depth", "object_id"};

class IPortSource;
class ShaderData;
class RenderGraphNodeData;
class ResourceManager;

/**
 * @brief Executable render pass payload, including its selected shader.
 *
 * The node's document id is its graph `id`, mirrored from `name` for the
 * graph editor and script API. A pass kind names a factory entry; @c shader owns the
 * selected CPU shader (null selects the kind's default recipe).
 */
struct PassNode
{
	std::string kind;
	PassShaderRef shader;
	bool operator==(const PassNode&) const = default;
};

/// A typed resource source has no shader or executable pass state.
struct DataNode
{
	std::string kind;
	bool operator==(const DataNode&) const = default;
};

/// Shared document layout surrounds distinct executable and resource payloads.
struct CPUNode
{
	std::variant<PassNode, DataNode> payload;
	static CPUNode ForKind(std::string kind);
	const std::string& Kind() const { return std::visit([](const auto& node) -> const std::string& { return node.kind; }, payload); }
	PassNode* Pass() { return std::get_if<PassNode>(&payload); }
	const PassNode* Pass() const { return std::get_if<PassNode>(&payload); }
	DataNode* Data() { return std::get_if<DataNode>(&payload); }
	const DataNode* Data() const { return std::get_if<DataNode>(&payload); }
	float       x = 0.0f;
	float       y = 0.0f;
	float       width = 0.0f;
	// Display aliases never replace graph identifiers or shader port names.
	std::string alias;
	std::map<std::string, std::string> inputAliases, outputAliases;

	bool operator==(const CPUNode&) const = default;
};

/** @brief CPU scene graph for editing, persistence and renderer publication. */
class RenderGraphData : public UID, public Graph<CPUPort, CPUNode>
{
public:
	using GraphT = Graph<CPUPort, CPUNode>;

	RenderGraphData() = default;
	~RenderGraphData();
	/// Builds the built-in scene graph from the declared pass ports.
	explicit RenderGraphData(const IPortSource& ports);

	RenderGraphData(const RenderGraphData&) = delete;
	RenderGraphData& operator=(const RenderGraphData&) = delete;
	RenderGraphData(RenderGraphData&&) = delete;
	RenderGraphData& operator=(RenderGraphData&&) = delete;

	/// Copies nodes, sockets and connections into an unpooled document with its own UID.
	std::unique_ptr<RenderGraphData> Clone() const;

	/// Exchanges document contents while preserving both object identities.
	void SwapContents(RenderGraphData& other) noexcept;

	std::map<std::string, GraphEndpoint> sceneOutputs;
	Selections<std::string> selections;
	/// Ordered node memberships; the CPU graph is an owned, editable projection.
	std::vector<ResourceRef<RenderGraphNodeData>> members;
	/// UID of each CPU node, including independently owned snapshot definitions.
	int NodeUid(const NodeType& node) const;
	/// Lookup a graph member by persistent node UID.
	NodeType* FindNodeUid(int uid);
	const NodeType* FindNodeUid(int uid) const;
	/// Removes a membership only when this graph owns its editable projection.
	bool RemoveNode(NodeType* node);
	/// Attach a standalone node definition to this graph exactly once.
	NodeType* Mount(const std::shared_ptr<RenderGraphNodeData>& definition);
	/// Insert a standalone definition at a specific membership index (undo replay).
	NodeType* MountAt(const std::shared_ptr<RenderGraphNodeData>& definition, std::size_t index);
	/// Mount using an independent graph-local name without renaming the resource.
	NodeType* MountAt(const std::shared_ptr<RenderGraphNodeData>& definition, std::size_t index,
	                  const std::string& localName);
	/// Bind an already-restored projection to its pooled definition.
	void BindMember(const std::shared_ptr<RenderGraphNodeData>& definition);
	/// Publish the editable CPU projection to the pooled definitions.
	void SyncMembers();
	/// Publish a single edited projection without changing its resource label.
	void SyncMember(const NodeType& node);
	/// Register the default graph's nodes in the same pool as the graph.
	void RegisterNodes(ResourceManager& resources);
	/// Explicitly register an unpooled graph and its local definitions in a pool.
	void AdoptNodes(ResourceManager& resources);
	/// Adopt an already validated snapshot graph into a pool, remapping every node UID.
	std::map<int, int> ImportNodes(ResourceManager& resources);
	/// Register an existing CPU node created through graph editor APIs.
	int RegisterNode(ResourceManager& resources, NodeType& node);
	/// Rebuild a graph-local projection after changing a pooled definition.
	void RefreshMember(int uid);
	/// Update the private graph projection after a pooled definition changes UID.
	void RemapMemberUids(const std::unordered_map<int, int>& remap) noexcept;
	/// Reserve explicit local identity when constructing an unpooled graph projection.
	int AssignLocalUid(NodeType& node);
	/// Attach a restored graph-local identity without claiming a pooled node.
	void AddSnapshotMember(int uid, const RenderGraphNodeData& definition);
	/// Copy the current CPU definition into an owned standalone snapshot.
	void SnapshotNode(NodeType& node);
	/// Resolve the owned definition without consulting a live resource pool.
	const RenderGraphNodeData* Definition(int uid) const;
	/// Replace a validated graph state, retaining already-owned node identities.
	void ReplaceContents(RenderGraphData& prepared) noexcept;
	/// Restore a validated record onto this graph without changing its graph UID.
	void RestoreOwned(const project::RenderGraphRecord& record, const IResourceResolver& pool);
	/// The current graph-local membership of a pooled node (if any).
	static bool IsMounted(const RenderGraphNodeData& definition);
	bool OwnsMember(const RenderGraphNodeData& definition) const;
	/// Returns true for an unpooled graph containing independent owned node copies.
	bool IsSnapshot() const { return members.empty() && !m_snapshotMembers.empty(); }
	std::set<std::string> ActiveNodes() const;

	/**
	 * @brief Stable hash of the topology-affecting content.
	 *
	 * Covers node names, pass kinds, shader identities, output tags and every
	 * connection. Editor aliases and layout (`x`, `y`) are excluded: editing them must not
	 * recompile the graph.
	 */
	std::uint64_t Hash() const;

private:
	std::vector<std::shared_ptr<RenderGraphNodeData>> m_snapshotMembers;
	std::vector<int> m_nodeUids;
	int m_nextLocalUid = 1;
	std::shared_ptr<const int> m_owner = std::make_shared<const int>(0);
	void RegisterLocalNodes();
public:

	template<class Archive>
	void serialize(Archive& ar)
	{
		ar(cereal::base_class<UID>(this));
		if constexpr (Archive::is_loading::value)
		{
			project::RenderGraphRecord record;
			ar(cereal::make_nvp("topology", record));
			const auto* input = dynamic_cast<const ResourceInputArchive*>(&ar);
			if (!input)
				throw cereal::Exception("Reading a render graph requires a resource pool");
			if (!project::RestoreGraph(*this, record, input->Pool(), input->MetadataOnly()))
				throw cereal::Exception("Could not restore render graph topology");
		}
		else
		{
			ar(cereal::make_nvp("topology", project::ToRecord(*this)));
		}
	}

};

std::optional<GraphOutputTag> BuiltInOutputTag(std::string_view kind, std::string_view port);
/// Reject a fixed interface that cannot be produced by its declared pass/shader.
void ValidateNodeInterface(const RenderGraphNodeData& definition);
CPUPorts EffectivePassPorts(const CPUNode& node, const IPortSource& catalog);
CPUPorts WithShaderPortNames(const CPUPorts& builtin, const CPUPorts& shaderPorts);
void ReconcilePassPorts(RenderGraphData& graph, RenderGraphData::NodeType& node, const CPUPorts& ports);

} // namespace neurus
