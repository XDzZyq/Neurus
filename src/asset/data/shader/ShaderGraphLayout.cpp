#include "asset/data/shader/ShaderGraphLayout.hpp"

#include "asset/data/shader/ShaderGraphData.hpp"

#include <algorithm>
#include <array>
#include <functional>
#include <map>
#include <set>
#include <unordered_map>
#include <vector>

namespace neurus {
namespace {
struct Point
{
	float x = 0.0f, y = 0.0f;
	Point& operator+=(Point other) { x += other.x; y += other.y; return *this; }
};

struct Size { float width = 0.0f, height = 0.0f; };

Size estimatedSize(const ShaderGraphData::NodeType& node)
{
	std::size_t inputLength = 0, outputLength = 0;
	for (const auto& input : node.inputs) inputLength = std::max(inputLength, input->name.size());
	for (const auto& output : node.outputs) outputLength = std::max(outputLength, output->name.size());
	const auto& value = node.data;
	const auto& title = value.operation.empty() ? value.label : value.operation;
	const float width = std::max({240.0f, 80.0f + 9.0f * (inputLength + outputLength),
		50.0f + 9.0f * std::min<std::size_t>(title.size(), 64)});
	const float height = 76.0f + 30.0f * std::max<std::size_t>({1, node.inputs.size(), node.outputs.size()});
	return {width, height};
}

void layoutFunction(ShaderGraphData& graph, const std::string& function)
{
	using Node = ShaderGraphData::NodeType;
	std::vector<Node*> nodes;
	std::unordered_map<std::string, int> nodeIds;
	for (auto& node : graph.nodes)
		if (node->data.function == function)
		{
			nodeIds.emplace(node->data.id, static_cast<int>(nodes.size()));
			nodes.push_back(node.get());
		}
	if (nodes.empty()) return;
	const auto findNode = [&](const std::string& id) {
		const auto found = nodeIds.find(id);
		return found == nodeIds.end() ? -1 : found->second;
	};
	std::vector<const ShaderGraphLoop*> loops;
	std::unordered_map<std::string, std::string> regionParents;
	std::unordered_map<std::string, int> regionLoops;
	for (const auto& region : graph.regions)
		if (region.function == function) regionParents.emplace(region.id, region.parent);
	for (const auto& loop : graph.loops)
		if (loop.function == function && findNode(loop.beginNode) >= 0 && findNode(loop.endNode) >= 0)
		{
			const int index = static_cast<int>(loops.size());
			loops.push_back(&loop);
			regionLoops.emplace(loop.headerRegion, index);
			regionLoops.emplace(loop.bodyRegion, index);
			regionLoops.emplace(loop.stepRegion, index);
		}
	const auto enclosingLoop = [&](std::string region) {
		std::set<std::string> visited;
		while (!region.empty() && visited.insert(region).second)
		{
			if (const auto found = regionLoops.find(region); found != regionLoops.end()) return found->second;
			const auto parent = regionParents.find(region);
			if (parent == regionParents.end()) break;
			region = parent->second;
		}
		return -1;
	};
	std::vector<int> parents(loops.size()), owners(nodes.size()), begins(nodes.size(), -1);
	for (int index = 0; index < static_cast<int>(loops.size()); ++index)
	{
		parents[index] = enclosingLoop(loops[index]->parent);
		begins[findNode(loops[index]->beginNode)] = index;
	}
	for (int id = 0; id < static_cast<int>(nodes.size()); ++id)
		owners[id] = enclosingLoop(nodes[id]->data.region);
	for (int index = 0; index < static_cast<int>(loops.size()); ++index)
	{
		owners[findNode(loops[index]->beginNode)] = index;
		owners[findNode(loops[index]->endNode)] = index;
	}
	struct Item
	{
		int node = -1, loop = -1, rank = 0, lane = 0;
		Size size;
		Point position;
		std::vector<int> contents;
	};
	struct Result { Size size; std::vector<int> contents; };
	std::vector<Point> positions(nodes.size());
	std::function<Result(int)> layout = [&](int container) {
		std::vector<Item> items;
		for (int id = 0; id < static_cast<int>(nodes.size()); ++id)
		{
			if (begins[id] >= 0 && parents[begins[id]] == container)
			{
				auto child = layout(begins[id]);
				Item item;
				item.loop = begins[id]; item.size = child.size; item.contents = std::move(child.contents);
				items.push_back(std::move(item));
			}
			else if (owners[id] == container)
			{
				Item item;
				item.node = id; item.size = estimatedSize(*nodes[id]); item.contents = {id};
				items.push_back(std::move(item));
			}
		}
		std::vector<int> nodeItems(nodes.size(), -1), loopItems(loops.size(), -1);
		for (int index = 0; index < static_cast<int>(items.size()); ++index)
		{
			if (items[index].loop >= 0) loopItems[items[index].loop] = index;
			else nodeItems[items[index].node] = index;
		}
		const auto directItem = [&](int id) {
			int owner = owners[id];
			if (owner == container) return nodeItems[id];
			while (owner >= 0 && parents[owner] != container) owner = parents[owner];
			return owner < 0 ? -1 : loopItems[owner];
		};
		std::vector<std::vector<int>> predecessors(items.size());
		for (int target = 0; target < static_cast<int>(nodes.size()); ++target)
		{
			const int to = directItem(target);
			if (to < 0) continue;
			for (const auto& input : nodes[target]->inputs)
			{
				const auto* source = input->incoming.from;
				if (!source) continue;
				const int sourceNode = findNode(source->owner->data.id);
				const int from = sourceNode < 0 ? -1 : directItem(sourceNode);
				if (from >= 0 && from != to) predecessors[to].push_back(from);
			}
		}
		std::vector<int> ranks(items.size(), -1);
		std::vector<bool> visiting(items.size());
		std::function<int(int)> rank = [&](int index) {
			if (ranks[index] >= 0) return ranks[index];
			if (visiting[index]) return 0;
			visiting[index] = true;
			int value = 0;
			for (const int source : predecessors[index]) value = std::max(value, rank(source) + 1);
			visiting[index] = false;
			return ranks[index] = value;
		};
		int lastRank = 0;
		for (int index = 0; index < static_cast<int>(items.size()); ++index)
			lastRank = std::max(lastRank, rank(index));
		for (int index = 0; index < static_cast<int>(items.size()); ++index)
		{
			auto& item = items[index];
			item.rank = ranks[index];
			if (item.node >= 0 && (nodes[item.node]->data.kind == ShaderNodeKind::LoopEnd
				|| (container < 0 && nodes[item.node]->data.kind == ShaderNodeKind::Output)))
				item.rank = lastRank + 1;
			if (container < 0) continue;
			std::string region = item.loop >= 0 ? loops[item.loop]->parent : nodes[item.node]->data.region;
			std::set<std::string> visited;
			while (!region.empty() && visited.insert(region).second)
			{
				if (region == loops[container]->headerRegion) { item.lane = 0; break; }
				if (region == loops[container]->bodyRegion) { item.lane = 1; break; }
				if (region == loops[container]->stepRegion) { item.lane = 2; break; }
				const auto parent = regionParents.find(region);
				if (parent == regionParents.end()) break;
				region = parent->second;
			}
			if (item.node == findNode(loops[container]->beginNode)) item.lane = 1;
		}
		std::map<int, float> widths, columns;
		for (const auto& item : items) widths[item.rank] = std::max(widths[item.rank], item.size.width);
		float x = 0.0f;
		for (const auto& [column, width] : widths) { columns[column] = x; x += width + 90.0f; }
		std::map<std::pair<int, int>, float> rows;
		std::array<float, 3> laneHeights{};
		for (auto& item : items)
		{
			const auto key = std::pair{item.lane, item.rank};
			item.position = {columns[item.rank], rows[key]};
			rows[key] += item.size.height + 42.0f;
			laneHeights[item.lane] = std::max(laneHeights[item.lane], rows[key] - 42.0f);
		}
		Result result;
		float left = 0.0f, top = 0.0f, right = 0.0f, bottom = 0.0f;
		bool first = true;
		for (auto& item : items)
		{
			if (container >= 0)
				for (int lane = 0; lane < item.lane; ++lane)
					if (laneHeights[lane] > 0) item.position.y += laneHeights[lane] + 42.0f;
			left = first ? item.position.x : std::min(left, item.position.x);
			top = first ? item.position.y : std::min(top, item.position.y);
			right = std::max(right, item.position.x + item.size.width);
			bottom = std::max(bottom, item.position.y + item.size.height);
			first = false;
			for (const int id : item.contents)
			{
				if (item.node == id) positions[id] = item.position;
				else positions[id] += item.position;
				result.contents.push_back(id);
			}
		}
		if (container >= 0 && !first)
		{
			const Point padding{24.0f - left, 52.0f - top};
			for (const int id : result.contents) positions[id] += padding;
			result.size = {std::max(360.0f, right - left + 48.0f),
				std::max(180.0f, bottom - top + 76.0f)};
		}
		else if (!first) result.size = {right - left, bottom - top};
		return result;
	};
	layout(-1);
	for (int id = 0; id < static_cast<int>(nodes.size()); ++id)
	{
		nodes[id]->data.x = positions[id].x;
		nodes[id]->data.y = positions[id].y;
		nodes[id]->data.positioned = true;
	}
}
} // namespace

void InitializeShaderGraphLayout(ShaderGraphData& graph)
{
	for (const auto& function : graph.functions) layoutFunction(graph, function.id);
}
} // namespace neurus
