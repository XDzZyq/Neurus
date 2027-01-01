/** @file RenderGraphRecord.hpp
 *  @brief Portable node and edge records for a pooled graph.
 */
#pragma once

#include "asset/data/render_graph/CPUPorts.hpp"
#include "asset/ResourceRef.hpp"
#include "asset/data/ShaderData.hpp"
#include "core/Serialize.hpp"

#include <cereal/archives/json.hpp>
#include <cereal/types/optional.hpp>
#include <cereal/types/map.hpp>
#include <cereal/types/string.hpp>
#include <cereal/types/vector.hpp>

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace neurus
{
using PassShaderRef = ResourceRef<const ShaderData>;
class IResourceResolver;
class RenderGraphData;
template<class, class> class Node;
struct CPUNode;

/// Stores the image declaration on each serialized output socket.
template<class Archive>
void serialize(Archive& ar, GraphOutputTag& tag)
{
	auto field = [&]<class Enum>(const char* name, Enum& value, Enum last) {
		// Check the archive value before narrowing it to the enum's byte.
		auto raw = static_cast<std::uint32_t>(value);
		ar(cereal::make_nvp(name, raw));
		if constexpr (Archive::is_loading::value)
		{
			if (raw > static_cast<std::uint32_t>(last))
				throw cereal::Exception(std::string("Invalid graph output tag field: ") + name);
			value = static_cast<Enum>(raw);
		}
	};
	field("format", tag.format, GraphFormat::R32Sfloat);
	field("usage", tag.usage, GraphUsage::DepthSampled);
	field("extent", tag.extent, GraphExtent::Shadow);
	field("layers", tag.layers, GraphLayers::Lights);
}
/// Stores a socket's metadata. Its direction comes from the input or output list.
template<class Archive>
void serialize(Archive& ar, CPUPort& port)
{
	ar(cereal::make_nvp("name", port.name),
	   cereal::make_nvp("type", port.type),
	   cereal::make_nvp("binding", port.binding),
	   cereal::make_nvp("location", port.location),
	   cereal::make_nvp("tag", port.tag));
	archive::Optional(ar, cereal::make_nvp("optional", port.optional));
}
}

namespace neurus::project
{

/// Graph-local presentation and membership; definitions live only in the pool.
struct RenderGraphNodeRecord
{
	int                                uid = 0;
	std::string                        name;
	float                              x = 0.0f;
	float                              y = 0.0f;
	float                              width = 0.0f;
	std::string                        alias;
	std::map<std::string, std::string>   inputAliases, outputAliases;

	bool operator==(const RenderGraphNodeRecord&) const = default;

	/**
	 * @brief Serializes the node.
	 * @tparam Archive Cereal archive type.
	 * @param ar Archive to read or write.
	 */
	template<class Archive>
	void serialize(Archive& ar)
	{
		ar(cereal::make_nvp("uid", uid));
		ar(cereal::make_nvp("name", name));
		ar(cereal::make_nvp("x", x), cereal::make_nvp("y", y));
		archive::Optional(ar, cereal::make_nvp("width", width));
		archive::Optional(ar, cereal::make_nvp("alias", alias),
		                  cereal::make_nvp("inputAliases", inputAliases),
		                  cereal::make_nvp("outputAliases", outputAliases));
	}
};

/**
 * @brief One saved connection: producer port to consumer port, by node UID.
 */
struct RenderGraphEdgeRecord
{
	int from = 0;
	std::string fromPort;
	int to = 0;
	std::string toPort;

	bool operator==(const RenderGraphEdgeRecord&) const = default;

	/**
	 * @brief Serializes the edge endpoints.
	 * @tparam Archive Cereal archive type.
	 * @param ar Archive to read or write.
	 */
	template<class Archive>
	void serialize(Archive& ar)
	{
		ar(cereal::make_nvp("from", from),
		   cereal::make_nvp("fromPort", fromPort),
		   cereal::make_nvp("to", to),
		   cereal::make_nvp("toPort", toPort));
	}
};

/**
 * @brief The whole document in its saved form.
 */
struct SceneOutputRecord
{
	std::string name;
	int node = 0;
	std::string port;
	bool operator==(const SceneOutputRecord&) const = default;

	template<class Archive>
	void serialize(Archive& ar)
	{
		ar(CEREAL_NVP(name), CEREAL_NVP(node), CEREAL_NVP(port));
	}
};

struct RenderGraphRecord
{
	std::vector<RenderGraphNodeRecord> nodes;
	std::vector<RenderGraphEdgeRecord> edges;
	std::vector<SceneOutputRecord> outputs;
	std::vector<int> selectedNodes;
	int activeNode = 0;
	std::uint32_t version = 4;

	bool operator==(const RenderGraphRecord&) const = default;

	/**
	 * @brief Serializes the node and edge lists.
	 * @tparam Archive Cereal archive type.
	 * @param ar Archive to read or write.
	 */
	template<class Archive>
	void serialize(Archive& ar)
	{
		ar(cereal::make_nvp("version", version));
		ar(cereal::make_nvp("nodes", nodes),
		   cereal::make_nvp("edges", edges),
		   cereal::make_nvp("outputs", outputs));
		archive::Optional(ar, cereal::make_nvp("selectedNodes", selectedNodes),
		                  cereal::make_nvp("activeNode", activeNode));
	}
};

/// Rebuilds the saved nodes and edges and reports shader mismatches.
bool RestoreGraph(RenderGraphData& graph, const RenderGraphRecord& record,
	              const IResourceResolver& pool, bool metadataOnly = false);

/// Captures one graph-local membership and its presentation.
RenderGraphNodeRecord ToRecord(const Node<CPUPort, CPUNode>& node);
/// Capture a standalone node's presentation with its explicit pooled identity.
RenderGraphNodeRecord ToRecord(const Node<CPUPort, CPUNode>& node, int uid);

/// Rebuilds one node from its UID definition in the resource pool.
std::unique_ptr<Node<CPUPort, CPUNode>> FromRecord(
	const RenderGraphNodeRecord& saved, const IResourceResolver& pool);

/// Flattens the saved topology, including both input and output sockets.
RenderGraphRecord ToRecord(const RenderGraphData& graph);

/// Rebuilds saved sockets and edges. Broken connections are reported in problems.
std::unique_ptr<RenderGraphData> FromRecord(
	const RenderGraphRecord& record, std::vector<std::string>& problems,
	const IResourceResolver* pool = nullptr);

/// Restores presentation/topology from the owning graph's snapshotted definitions.
std::unique_ptr<RenderGraphData> FromRecord(
	const RenderGraphRecord& record, std::vector<std::string>& problems,
	const RenderGraphData& source);

} // namespace neurus::project
