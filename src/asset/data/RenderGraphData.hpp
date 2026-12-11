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
#include <vector>
#include <variant>

namespace neurus {

inline constexpr std::array<std::string_view, 3> kSceneOutputNames = {"color", "depth", "object_id"};

class IPortSource;
class ShaderData;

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
	std::set<std::string> ActiveNodes() const;

	/**
	 * @brief Stable hash of the topology-affecting content.
	 *
	 * Covers node names, pass kinds, shader identities, output tags and every
	 * connection. Editor aliases and layout (`x`, `y`) are excluded: editing them must not
	 * recompile the graph.
	 */
	std::uint64_t Hash() const;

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
			if (!project::RestoreGraph(*this, record, input->Pool()))
				throw cereal::Exception("Could not restore render graph topology");
		}
		else
		{
			ar(cereal::make_nvp("topology", project::ToRecord(*this)));
		}
	}

};

std::optional<GraphOutputTag> BuiltInOutputTag(std::string_view kind, std::string_view port);
CPUPorts EffectivePassPorts(const CPUNode& node, const IPortSource& catalog);

/// True when authored or draft inputs extend the built-in contract with graph data.
bool HasDataInputExtensions(const RenderGraphData::NodeType& node, const IPortSource& catalog);
CPUPorts WithShaderPortNames(const CPUPorts& builtin, const CPUPorts& shaderPorts);
void ReconcilePassPorts(RenderGraphData& graph, RenderGraphData::NodeType& node, const CPUPorts& ports);

} // namespace neurus
