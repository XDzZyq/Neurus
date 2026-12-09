/**
 * @file GraphMultiMorphism.hpp
 * @brief One-to-many node mapping with one image per source socket.
 */
#pragma once

#include "core/Graph.hpp"

#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace neurus {

/**
 * @brief Expands a source node into target nodes while preserving socket incidence.
 *
 * The expansion callback may add internal sockets and edges. Each source socket
 * selects exactly one target socket, so ordinary source edges remain unambiguous.
 */
template<class GraphA, class GraphB>
class GraphMultiMorphism
{
public:
	using NodeA = typename GraphA::NodeType;
	using NodeB = typename GraphB::NodeType;
	using SocketInA = typename GraphA::SocketInT;
	using SocketOutA = typename GraphA::SocketOutT;
	using SocketInB = typename GraphB::SocketInT;
	using SocketOutB = typename GraphB::SocketOutT;
	using ConnectionA = typename GraphA::ConnectionT;
	using ConnectionB = typename GraphB::ConnectionT;

	struct Policy
	{
		std::function<std::vector<NodeB*>(const NodeA&, GraphB&)> expandNode;
		std::function<SocketInB*(const SocketInA&, const std::vector<NodeB*>&)> mapInput;
		std::function<SocketOutB*(const SocketOutA&, const std::vector<NodeB*>&)> mapOutput;
	};

	struct Report
	{
		std::vector<std::string> problems;
		bool Ok() const { return problems.empty(); }
	};

	class Correspondence
	{
	public:
		bool RecordNode(const NodeA& source, std::vector<NodeB*> images)
		{
			return m_nodes.emplace(&source, std::move(images)).second;
		}
		bool RecordSocket(const SocketInA& source, SocketInB& image)
		{
			return m_inputs.emplace(&source, &image).second;
		}
		bool RecordSocket(const SocketOutA& source, SocketOutB& image)
		{
			return m_outputs.emplace(&source, &image).second;
		}
		bool RecordConnection(const ConnectionA& source, const ConnectionB& image)
		{
			return source.from && image.from && m_edges.emplace(&source, &image).second;
		}

		const std::vector<NodeB*>* ImagesOf(const NodeA* node) const
		{
			const auto found = m_nodes.find(node);
			return found == m_nodes.end() ? nullptr : &found->second;
		}
		SocketInB* ImageOf(const SocketInA* socket) const
		{
			const auto found = m_inputs.find(socket);
			return found == m_inputs.end() ? nullptr : found->second;
		}
		SocketOutB* ImageOf(const SocketOutA* socket) const
		{
			const auto found = m_outputs.find(socket);
			return found == m_outputs.end() ? nullptr : found->second;
		}
		const ConnectionB* ImageOf(const ConnectionA* edge) const
		{
			const auto found = m_edges.find(edge);
			return found == m_edges.end() ? nullptr : found->second;
		}
		bool IsTotal(const GraphA& source) const { return Validate(source).Ok(); }
		bool PreservesIncidence() const
		{
			for (const auto& [source, image] : m_edges)
				if (!MatchesEndpoints(*source, *image)) return false;
			return true;
		}
		Report Validate(const GraphA& source) const
		{
			Report report;
			for (const auto& node : source.nodes)
			{
				const auto* images = ImagesOf(node.get());
				if (!images || images->empty())
				{
					report.problems.push_back("node '" + node->name + "' is not mapped");
					continue;
				}
				for (const auto& socket : node->inputs)
					if (!ImageOf(socket.get()) || !Contains(*images, ImageOf(socket.get())->owner))
						report.problems.push_back("input socket '" + node->name + "." + socket->name + "' is not mapped to its expansion");
				for (const auto& socket : node->outputs)
					if (!ImageOf(socket.get()) || !Contains(*images, ImageOf(socket.get())->owner))
						report.problems.push_back("output socket '" + node->name + "." + socket->name + "' is not mapped to its expansion");
			}
			for (const auto* edge : source.Connections())
				if (!ImageOf(edge) || !MatchesEndpoints(*edge, *ImageOf(edge)))
					report.problems.push_back("connection '" + edge->from->owner->name + "." + edge->from->name
						+ " -> " + edge->to->owner->name + "." + edge->to->name + "' is not mapped");
			return report;
		}
	private:
		static bool Contains(const std::vector<NodeB*>& images, const NodeB* node)
		{
			return std::find(images.begin(), images.end(), node) != images.end();
		}
		bool MatchesEndpoints(const ConnectionA& source, const ConnectionB& image) const
		{
			if (!source.from || !image.from) return false;
			const auto* from = ImagesOf(source.from->owner);
			const auto* to = ImagesOf(source.to->owner);
			return from && to
			    && ImageOf(source.from) == image.from && ImageOf(source.to) == image.to
			    && Contains(*from, image.from->owner) && Contains(*to, image.to->owner);
		}
		std::unordered_map<const NodeA*, std::vector<NodeB*>> m_nodes;
		std::unordered_map<const SocketInA*, SocketInB*> m_inputs;
		std::unordered_map<const SocketOutA*, SocketOutB*> m_outputs;
		std::unordered_map<const ConnectionA*, const ConnectionB*> m_edges;
	};

	struct Result
	{
		GraphB target;
		Correspondence images;
	};

	explicit GraphMultiMorphism(Policy policy) : m_policy(std::move(policy)) {}

	void MapNode(Result& result, const NodeA& source) const
	{
		if (!m_policy.expandNode || result.images.ImagesOf(&source)) return;
		auto images = m_policy.expandNode(source, result.target);
		for (auto* image : images)
			if (!image || result.target.NodeIndex(image) == result.target.NodeCount())
				throw std::invalid_argument("GraphMultiMorphism: expansion returned a foreign node");
		result.images.RecordNode(source, std::move(images));
		const auto& mapped = *result.images.ImagesOf(&source);
		for (const auto& input : source.inputs)
			if (m_policy.mapInput)
				if (auto* image = m_policy.mapInput(*input, mapped))
				{
					if (std::find(mapped.begin(), mapped.end(), image->owner) == mapped.end())
						throw std::invalid_argument("GraphMultiMorphism: input maps outside its expansion");
					result.images.RecordSocket(*input, *image);
				}
		for (const auto& output : source.outputs)
			if (m_policy.mapOutput)
				if (auto* image = m_policy.mapOutput(*output, mapped))
				{
					if (std::find(mapped.begin(), mapped.end(), image->owner) == mapped.end())
						throw std::invalid_argument("GraphMultiMorphism: output maps outside its expansion");
					result.images.RecordSocket(*output, *image);
				}
	}

	bool MapConnect(Result& result, const ConnectionA& edge) const
	{
		if (!edge.from || result.images.ImageOf(&edge)) return false;
		auto* output = result.images.ImageOf(edge.from);
		auto* input = result.images.ImageOf(edge.to);
		if (!output || !input) return false;
		if (!input->IsConnected() && !result.target.Connect(output, input)) return false;
		if (input->incoming.from != output) return false;
		return result.images.RecordConnection(edge, input->incoming);
	}

	Result Map(const GraphA& source) const
	{
		Result result;
		for (const auto& node : source.nodes) MapNode(result, *node);
		for (const auto* edge : source.Connections()) MapConnect(result, *edge);
		return result;
	}

private:
	Policy m_policy;
};

} // namespace neurus
