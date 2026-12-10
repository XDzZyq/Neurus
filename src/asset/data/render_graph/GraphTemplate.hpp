/** @file GraphTemplate.hpp
 *  @brief Detached, package-independent input for project render-graph imports.
 */
#pragma once

#include "asset/data/render_graph/GraphOutputTag.hpp"
#include "asset/data/render_graph/RenderGraphRecord.hpp"

#include <filesystem>
#include <functional>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace neurus::project
{

/// Application-resolved immutable package source. Paths are validated again by the loader.
struct TemplateAssetSource
{
	std::filesystem::path packageRoot;
	std::filesystem::path sourcePath;
};

/// A pass's source and socket declarations before any project UID is allocated.
struct PreparedPassTemplate
{
	std::string qualifiedId;
	std::string defaultId;
	std::string kind;
	std::string computeSource;
	std::map<std::string, GraphOutputTag> outputTags;
};

/// Local names and paths have been resolved; Editor maps them to project UIDs.
struct PreparedGraphNode
{
	std::string id;
	std::string kind;
	std::string shaderKey;
	float x = 0, y = 0;
	std::map<std::string, GraphOutputTag> outputTags;
};

struct PreparedGraphTemplate
{
	std::string qualifiedId;
	std::map<std::string, std::string> computeSources;
	std::vector<PreparedGraphNode> nodes;
	std::vector<RenderGraphEdgeRecord> edges;
	std::vector<SceneOutputRecord> outputs;
};

/// Decode an installed pass as data, including its package-local include closure.
PreparedPassTemplate LoadPassTemplate(const TemplateAssetSource& source, std::string qualifiedId);

/// Resolve graph-local shaders and same-plugin pass references before Editor mutation.
PreparedGraphTemplate LoadGraphTemplate(
	const TemplateAssetSource& source, std::string qualifiedId,
	const std::function<PreparedPassTemplate(std::string_view)>& resolvePass);

} // namespace neurus::project
