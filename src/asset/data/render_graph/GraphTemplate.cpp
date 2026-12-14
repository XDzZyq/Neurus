#include "asset/data/render_graph/GraphTemplate.hpp"
#include "asset/AssetStore.hpp"
#include "asset/data/ShaderData.hpp"

#include <nlohmann/json.hpp>

#include <fstream>
#include <iterator>
#include <stdexcept>
#include <utility>

namespace neurus::project
{
namespace
{

using Json = nlohmann::json;

std::string utf8Path(const std::filesystem::path& path)
{
	const auto value = path.generic_u8string();
	return {value.begin(), value.end()};
}

std::filesystem::path packageFile(const std::filesystem::path& root, const std::filesystem::path& relative)
{
	if (relative.empty() || relative.is_absolute() || relative.has_root_name())
		throw std::invalid_argument("Template asset path must be package-relative");
	const auto canonicalRoot = std::filesystem::weakly_canonical(root);
	const auto path = std::filesystem::weakly_canonical(canonicalRoot / relative);
	const auto within = path.lexically_relative(canonicalRoot);
	if (within.empty() || *within.begin() == ".." || !std::filesystem::is_regular_file(path))
		throw std::invalid_argument("Template asset escapes or is missing from the plugin package: " + utf8Path(relative));
	return path;
}

std::filesystem::path packageSource(const TemplateAssetSource& source)
{
	return packageFile(source.packageRoot, std::filesystem::relative(source.sourcePath, source.packageRoot));
}

std::string readText(const std::filesystem::path& path)
{
	if (std::filesystem::file_size(path) > 1024 * 1024)
		throw std::invalid_argument("Template asset exceeds the 1 MiB source limit: " + utf8Path(path));
	std::ifstream input(path, std::ios::binary);
	if (!input) throw std::runtime_error("Cannot open template asset: " + utf8Path(path));
	return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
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
	const auto document = packageSource(source).lexically_relative(std::filesystem::canonical(source.packageRoot));
	const auto store = AssetStore::Open(source.packageRoot).DeclaringDocument(document);
	std::string error;
	auto code = ShaderData::ReadSource(store.Bind(relative), &error);
	if (!code) throw std::invalid_argument(error);
	return std::move(*code);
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

} // namespace neurus::project
