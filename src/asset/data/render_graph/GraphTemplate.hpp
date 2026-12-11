/** @file GraphTemplate.hpp
 *  @brief Detached pass contribution data before project pool admission.
 */
#pragma once

#include "asset/data/render_graph/GraphOutputTag.hpp"

#include <filesystem>
#include <map>
#include <string>

namespace neurus::project
{

/// Editor-resolved package source. Paths are validated again by the loader.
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

/// Decode an installed pass as data, including its package-local include closure.
PreparedPassTemplate LoadPassTemplate(const TemplateAssetSource& source, std::string qualifiedId);

} // namespace neurus::project
