#include "asset/data/render_graph/GraphTemplate.hpp"

#include <nlohmann/json.hpp>

#include <cmath>
#include <fstream>
#include <iterator>
#include <set>
#include <sstream>
#include <stdexcept>
#include <utility>

namespace neurus::project
{
namespace
{

using Json = nlohmann::json;

std::filesystem::path packageFile(const std::filesystem::path& root, const std::filesystem::path& relative)
{
	if (relative.empty() || relative.is_absolute() || relative.has_root_name())
		throw std::invalid_argument("Template asset path must be package-relative");
	const auto canonicalRoot = std::filesystem::weakly_canonical(root);
	const auto path = std::filesystem::weakly_canonical(canonicalRoot / relative);
	const auto within = path.lexically_relative(canonicalRoot);
	if (within.empty() || *within.begin() == ".." || !std::filesystem::is_regular_file(path))
		throw std::invalid_argument("Template asset escapes or is missing from the plugin package: " + relative.string());
	return path;
}

std::filesystem::path packageSource(const TemplateAssetSource& source)
{
	return packageFile(source.packageRoot, source.sourcePath.lexically_relative(source.packageRoot));
}

std::string readText(const std::filesystem::path& path)
{
	if (std::filesystem::file_size(path) > 1024 * 1024)
		throw std::invalid_argument("Template asset exceeds the 1 MiB source limit: " + path.string());
	std::ifstream input(path, std::ios::binary);
	if (!input) throw std::runtime_error("Cannot open template asset: " + path.string());
	return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

std::string expandIncludes(const std::filesystem::path& root, const std::filesystem::path& path,
	                       std::set<std::filesystem::path>& active, int depth = 0)
{
	if (depth > 16 || !active.insert(path).second)
		throw std::invalid_argument("Shader include cycle or excessive depth at " + path.string());
	std::istringstream stream(readText(path));
	std::string line, result;
	while (std::getline(stream, line))
	{
		const auto marker = line.find("#include");
		if (marker == line.find_first_not_of(" \t") && marker != std::string::npos)
		{
			const auto quote = line.find('"', marker + 8);
			const auto end = quote == std::string::npos ? quote : line.find('"', quote + 1);
			if (quote == std::string::npos || end == std::string::npos)
				throw std::invalid_argument("Only quoted local shader includes are supported");
			const auto include = packageFile(root, path.parent_path().lexically_relative(root) /
			                                       line.substr(quote + 1, end - quote - 1));
			result += expandIncludes(root, include, active, depth + 1);
		}
		else result += line + '\n';
		if (result.size() > 1024 * 1024)
			throw std::invalid_argument("Expanded template shader exceeds the 1 MiB source limit");
	}
	active.erase(path);
	return result;
}

Json readTemplate(const TemplateAssetSource& source)
{
	const auto json = Json::parse(readText(packageSource(source)));
	if (!json.is_object() || json.value("schema_version", 0) != 1)
		throw std::invalid_argument("Unsupported template schema_version");
	return json;
}

std::string computePath(const Json& shader)
{
	if (!shader.is_object() || !shader.contains("compute") || shader.size() != 1)
		throw std::invalid_argument("V1 pass shader must be an object with one compute path");
	return shader.at("compute").get<std::string>();
}

std::string computeSource(const TemplateAssetSource& source, const Json& shader)
{
	const auto relative = computePath(shader);
	if (!relative.ends_with(".comp.glsl"))
		throw std::invalid_argument("V1 pass template requires a compute GLSL shader");
	const auto path = packageFile(source.packageRoot, relative);
	std::set<std::filesystem::path> includes;
	return expandIncludes(std::filesystem::weakly_canonical(source.packageRoot), path, includes);
}

template<class Enum>
Enum namedValue(const Json& value, const std::map<std::string, Enum>& names, const char* field)
{
	const auto name = value.get<std::string>();
	const auto found = names.find(name);
	if (found == names.end()) throw std::invalid_argument(std::string("Unknown template output ") + field + ": " + name);
	return found->second;
}

GraphOutputTag outputTag(const Json& value)
{
	if (!value.is_object()) throw std::invalid_argument("Template output tag must be an object");
	GraphOutputTag tag;
	tag.format = namedValue(value.at("format"), std::map<std::string, GraphFormat>{
		{"none", GraphFormat::None}, {"rgba16f", GraphFormat::Rgba16f},
		{"rgba8_srgb", GraphFormat::Rgba8Srgb}, {"rgba8_unorm", GraphFormat::Rgba8Unorm},
		{"r8_unorm", GraphFormat::R8Unorm}, {"r32_uint", GraphFormat::R32Uint},
		{"d32_sfloat", GraphFormat::D32Sfloat}, {"r32_sfloat", GraphFormat::R32Sfloat}}, "format");
	tag.usage = namedValue(Json(value.value("usage", std::string("storage_sampled"))),
		std::map<std::string, GraphUsage>{{"logical", GraphUsage::Logical},
		{"color_sampled", GraphUsage::ColorSampled}, {"storage_sampled", GraphUsage::StorageSampled},
		{"depth_sampled", GraphUsage::DepthSampled}}, "usage");
	tag.extent = namedValue(Json(value.value("extent", std::string("render"))),
		std::map<std::string, GraphExtent>{{"render", GraphExtent::Render}, {"shadow", GraphExtent::Shadow}}, "extent");
	tag.layers = namedValue(Json(value.value("layers", std::string("one"))),
		std::map<std::string, GraphLayers>{{"one", GraphLayers::Single}, {"lights", GraphLayers::Lights}}, "layers");
	return tag;
}

std::map<std::string, GraphOutputTag> outputTags(const Json& definition)
{
	std::map<std::string, GraphOutputTag> tags;
	if (!definition.contains("outputs")) return tags;
	if (!definition.at("outputs").is_object())
		throw std::invalid_argument("Pass template outputs must be an object");
	for (auto it = definition.at("outputs").begin(); it != definition.at("outputs").end(); ++it)
		tags.emplace(it.key(), outputTag(it.value()));
	return tags;
}

} // namespace

PreparedPassTemplate LoadPassTemplate(const TemplateAssetSource& source, std::string qualifiedId)
{
	const auto definition = readTemplate(source);
	PreparedPassTemplate prepared;
	prepared.qualifiedId = std::move(qualifiedId);
	const auto colon = prepared.qualifiedId.find(':');
	if (colon == std::string::npos || colon + 1 == prepared.qualifiedId.size())
		throw std::invalid_argument("Pass template ID must be provider:id");
	prepared.defaultId = definition.value("id", prepared.qualifiedId.substr(colon + 1));
	prepared.kind = definition.value("kind", std::string("CustomComputePass"));
	if (prepared.kind != "CustomComputePass")
		throw std::invalid_argument("V1 pass templates require CustomComputePass");
	prepared.outputTags = outputTags(definition);
	prepared.computeSource = computeSource(source, definition.at("shader"));
	return prepared;
}

PreparedGraphTemplate LoadGraphTemplate(
	const TemplateAssetSource& source, std::string qualifiedId,
	const std::function<PreparedPassTemplate(std::string_view)>& resolvePass)
{
	const auto definition = readTemplate(source);
	PreparedGraphTemplate prepared;
	prepared.qualifiedId = std::move(qualifiedId);
	const auto colon = prepared.qualifiedId.find(':');
	if (colon == std::string::npos || colon + 1 == prepared.qualifiedId.size())
		throw std::invalid_argument("Graph template ID must be provider:id");
	const auto nameSpace = prepared.qualifiedId.substr(0, colon);
	std::set<std::string> declaredShaders;
	if (definition.contains("shaders"))
	{
		const auto& shaders = definition.at("shaders");
		if (!shaders.is_object()) throw std::invalid_argument("Graph template shaders must be an object");
		for (auto it = shaders.begin(); it != shaders.end(); ++it)
		{
			declaredShaders.insert(it.key());
			prepared.computeSources.emplace(it.key(), computeSource(source, it.value()));
		}
	}
	const auto& nodes = definition.at("nodes");
	if (!nodes.is_array() || nodes.empty()) throw std::invalid_argument("Graph template nodes must be a nonempty array");
	std::set<std::string> ids;
	for (const auto& entry : nodes)
	{
		PreparedGraphNode node;
		node.id = entry.at("id").get<std::string>();
		node.x = entry.value("x", 0.0f);
		node.y = entry.value("y", 0.0f);
		if (node.id.empty() || !ids.insert(node.id).second || !std::isfinite(node.x) || !std::isfinite(node.y))
			throw std::invalid_argument("Invalid or duplicate graph template node ID or position");
		if (entry.contains("template"))
		{
			const auto passId = entry.at("template").get<std::string>();
			if (!passId.starts_with(nameSpace + ":"))
				throw std::invalid_argument("Graph templates can reference passes from their own plugin only");
			if (declaredShaders.contains(passId))
				throw std::invalid_argument("Graph-local shader ID collides with referenced pass ID: " + passId);
			const auto pass = resolvePass(passId);
			node.kind = pass.kind;
			node.shaderKey = passId;
			node.outputTags = pass.outputTags;
			prepared.computeSources.try_emplace(passId, pass.computeSource);
		}
		else
		{
			node.kind = entry.at("kind").get<std::string>();
			node.shaderKey = entry.value("shader", std::string{});
			node.outputTags = outputTags(entry);
			if (!node.shaderKey.empty() && !declaredShaders.contains(node.shaderKey))
				throw std::invalid_argument("Unknown graph-local shader ID: " + node.shaderKey);
		}
		prepared.nodes.push_back(std::move(node));
	}
	const auto& edges = definition.at("edges");
	const auto& outputs = definition.at("outputs");
	if (!edges.is_array() || !outputs.is_array())
		throw std::invalid_argument("Graph template edges and outputs must be arrays");
	for (const auto& edge : edges)
		prepared.edges.push_back({edge.at("from").get<std::string>(), edge.at("fromPort").get<std::string>(),
		                          edge.at("to").get<std::string>(), edge.at("toPort").get<std::string>()});
	for (const auto& output : outputs)
		prepared.outputs.push_back({output.at("name").get<std::string>(), output.at("node").get<std::string>(),
		                            output.at("port").get<std::string>()});
	return prepared;
}

} // namespace neurus::project
