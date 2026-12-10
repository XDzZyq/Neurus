#include "editor/Editor.hpp"

#include "editor/RenderManager.hpp"
#include "editor/events/GraphEvents.hpp"
#include "editor/events/OperationEvents.hpp"
#include "editor/events/ShaderEvents.hpp"
#include "asset/data/RenderGraphData.hpp"
#include "asset/data/render_graph/CPUGraphValidation.hpp"
#include "shader/ComputeShader.hpp"
#include "shader/ShaderParser.hpp"
#include "shader/BuiltInRenderData.hpp"

#include <nlohmann/json.hpp>

#include <cmath>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace neurus {
namespace {

using Json = nlohmann::json;

std::filesystem::path TemplateFile(const std::filesystem::path& root, const std::filesystem::path& relative)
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

std::string ReadTemplateText(const std::filesystem::path& path)
{
	if (std::filesystem::file_size(path) > 1024 * 1024)
		throw std::invalid_argument("Template asset exceeds the 1 MiB source limit: " + path.string());
	std::ifstream input(path, std::ios::binary);
	if (!input) throw std::runtime_error("Cannot open template asset: " + path.string());
	return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

std::string ExpandTemplateIncludes(const std::filesystem::path& root, const std::filesystem::path& path,
	                               std::set<std::filesystem::path>& active, int depth = 0)
{
	if (depth > 16 || !active.insert(path).second)
		throw std::invalid_argument("Shader include cycle or excessive depth at " + path.string());
	std::istringstream stream(ReadTemplateText(path));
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
			const auto include = TemplateFile(root, path.parent_path().lexically_relative(root) /
			                                          line.substr(quote + 1, end - quote - 1));
			result += ExpandTemplateIncludes(root, include, active, depth + 1);
		}
		else result += line + '\n';
		if (result.size() > 1024 * 1024)
			throw std::invalid_argument("Expanded template shader exceeds the 1 MiB source limit");
	}
	active.erase(path);
	return result;
}

Json ReadTemplateJson(const std::filesystem::path& path)
{
	const auto json = Json::parse(ReadTemplateText(path));
	if (!json.is_object() || json.value("schema_version", 0) != 1)
		throw std::invalid_argument("Unsupported template schema_version");
	return json;
}

std::string ComputeTemplatePath(const Json& shader)
{
	if (!shader.is_object() || !shader.contains("compute") || shader.size() != 1)
		throw std::invalid_argument("V1 pass shader must be an object with one compute path");
	return shader.at("compute").get<std::string>();
}

neurus::GraphOutputTag TemplateOutputTag(const Json& value)
{
	if (!value.is_object()) throw std::invalid_argument("Template output tag must be an object");
	const auto format = value.at("format").get<std::string>();
	const auto extent = value.value("extent", std::string("render"));
	const auto layers = value.value("layers", std::string("one"));
	const auto usage = value.value("usage", std::string("storage_sampled"));
	neurus::GraphOutputTag tag;
	const std::map<std::string, neurus::GraphFormat> formats = {
		{"none", neurus::GraphFormat::None}, {"rgba16f", neurus::GraphFormat::Rgba16f},
		{"rgba8_srgb", neurus::GraphFormat::Rgba8Srgb}, {"rgba8_unorm", neurus::GraphFormat::Rgba8Unorm},
		{"r8_unorm", neurus::GraphFormat::R8Unorm}, {"r32_uint", neurus::GraphFormat::R32Uint},
		{"d32_sfloat", neurus::GraphFormat::D32Sfloat}, {"r32_sfloat", neurus::GraphFormat::R32Sfloat}};
	const std::map<std::string, neurus::GraphUsage> usages = {
		{"logical", neurus::GraphUsage::Logical}, {"color_sampled", neurus::GraphUsage::ColorSampled},
		{"storage_sampled", neurus::GraphUsage::StorageSampled}, {"depth_sampled", neurus::GraphUsage::DepthSampled}};
	const auto foundFormat = formats.find(format);
	const auto foundUsage = usages.find(usage);
	if (foundFormat == formats.end() || foundUsage == usages.end())
		throw std::invalid_argument("Unknown template output format or usage");
	tag.format = foundFormat->second;
	tag.usage = foundUsage->second;
	if (extent == "render") tag.extent = neurus::GraphExtent::Render;
	else if (extent == "shadow") tag.extent = neurus::GraphExtent::Shadow;
	else throw std::invalid_argument("Unknown template output extent");
	if (layers == "one") tag.layers = neurus::GraphLayers::Single;
	else if (layers == "lights") tag.layers = neurus::GraphLayers::Lights;
	else throw std::invalid_argument("Unknown template output layers");
	return tag;
}

std::map<std::string, neurus::GraphOutputTag> TemplateOutputTags(const Json& definition)
{
	std::map<std::string, neurus::GraphOutputTag> tags;
	if (!definition.contains("outputs")) return tags;
	if (!definition.at("outputs").is_object())
		throw std::invalid_argument("Pass template outputs must be an object");
	for (auto it = definition.at("outputs").begin(); it != definition.at("outputs").end(); ++it)
		tags.emplace(it.key(), TemplateOutputTag(it.value()));
	return tags;
}

std::shared_ptr<neurus::ComputeShader> PrepareTemplateShader(const std::filesystem::path& root,
	                                                         const std::filesystem::path& relative,
	                                                         const std::string& name)
{
	const auto path = TemplateFile(root, relative);
	if (neurus::ShaderTypeFromPath(path.string()) != neurus::ShaderType::COMPUTE)
		throw std::invalid_argument("V1 pass template requires a compute GLSL shader");
	std::set<std::filesystem::path> includes;
	const auto source = ExpandTemplateIncludes(std::filesystem::weakly_canonical(root), path, includes);
	auto shader = std::make_shared<neurus::ComputeShader>(name);
	auto& unit = shader->GetStage(neurus::ShaderType::COMPUTE);
	unit.code = source;
	unit.path.clear(); // The project saves the complete editable source, never a plugin-store path.
	unit.parsed = neurus::ShaderParser::ParseShaderStructure(source);
	if (unit.parsed.IsEmpty() || !unit.parsed.ast.error.empty() || !shader->CompileToSpv())
		throw std::invalid_argument("Could not compile plugin shader: " + relative.string() + ": " + unit.compileError);
	return shader;
}

int PoolShader(ResourceManager& resources, const std::shared_ptr<ShaderData>& shader,
               const std::string& name)
{
    const int uid = resources.Register(shader);
    const std::string unique = resources.SetName(uid, name);
    shader->SetName(unique.empty() ? name : unique);
    return uid;
}

} // namespace

void Editor::OnAddGraphDocumentTemplate(const editor::intent::AddGraphDocumentTemplate& e)
{
	std::string error;
	int importedUid = 0;
	const bool ownScope = !ed_operations.HasOpenScope();
	try
	{
		const auto view = GetRenderGraphView();
		const int currentUid = view.graph ? view.graph->GetObjectID() : 0;
		if (e.target.projectEpoch != view.projectEpoch || e.target.graphUid != currentUid
		    || e.target.revision != view.revision)
			throw std::invalid_argument("Render graph document changed before template insertion");
		if (!std::isfinite(e.x) || !std::isfinite(e.y))
			throw std::invalid_argument("Graph layout coordinates must be finite");
		if (!ed_graphTemplateResolver)
			throw std::runtime_error("Plugin template catalog is unavailable");
		const auto source = ed_graphTemplateResolver(e.qualifiedId, false);
		if (!source || (e.catalogGeneration && source->generation != e.catalogGeneration))
			throw std::invalid_argument("Pass template is unavailable or its catalog selection is stale");
		const auto path = TemplateFile(source->packageRoot,
		                                source->sourcePath.lexically_relative(source->packageRoot));
		const auto definition = ReadTemplateJson(path);
		const auto kind = definition.value("kind", std::string("CustomComputePass"));
		if (kind != "CustomComputePass")
			throw std::invalid_argument("V1 pass templates require CustomComputePass");
		const auto shaderPath = ComputeTemplatePath(definition.at("shader"));
		const auto outputTags = TemplateOutputTags(definition);
		auto shader = PrepareTemplateShader(source->packageRoot, shaderPath, e.qualifiedId);

		ed_eventBus.Emit(editor::event::ShaderEditingFinishRequested{});
		if (ownScope) ed_operations.BeginCommandScope("Add Pass Template");
		importedUid = PoolShader(*ed_resources, shader, e.qualifiedId);
		std::string node;
		if (!currentUid)
			ed_eventBus.Emit(editor::intent::CreateRenderGraph{&error});
		if (error.empty())
		{
			std::string desired = e.id;
			if (desired.empty())
			{
				const auto colon = e.qualifiedId.find(':');
				const auto base = definition.value("id", e.qualifiedId.substr(colon + 1));
				desired = base;
				for (int suffix = 2; ed_renderManager->GraphData()->FindNode(desired); ++suffix)
					desired = base + "_" + std::to_string(suffix);
			}
			ed_eventBus.Emit(editor::intent::AddRenderGraphNode{
				kind, desired, &node, &error, std::pair{e.x, e.y}});
		}
		if (error.empty())
			ed_eventBus.Emit(editor::intent::SetRenderGraphShader{node, importedUid, &error});
		for (const auto& [port, tag] : outputTags)
		{
			if (!error.empty()) break;
			ed_eventBus.Emit(editor::intent::SetRenderGraphTag{{node, port}, tag, &error});
		}
		if (error.empty())
		{
			const auto diagnostics = ValidateCPUGraph(*ed_renderManager->GraphData(), ed_renderManager->Defaults());
			if (!diagnostics.empty()) error = diagnostics.front().message;
		}
		if (error.empty())
		{
			if (e.createdId) *e.createdId = node;
			ed_eventBus.Emit(editor::event::GraphNodeSelectionRequested{
				ed_renderManager->GraphData()->GetObjectID(), node});
		}
	}
	catch (const std::exception& failure) { error = failure.what(); }
	if (ownScope)
	{
		const auto commitError = ed_operations.EndCommandScope(error.empty());
		if (error.empty()) error = commitError;
	}
	else if (!error.empty())
		ed_eventBus.Emit(editor::event::OperationRejected{error});
	if (!error.empty() && importedUid)
		ed_renderManager->DiscardCreation(importedUid);
	if (e.error) *e.error = error;
	else ed_renderManager->SetGraphEditError(error);
}

void Editor::OnApplyGraphDocumentTemplate(const editor::intent::ApplyGraphDocumentTemplate& e)
{
	struct PreparedNode
	{
		std::string id, kind, shaderKey;
		float x = 0, y = 0;
		std::map<std::string, GraphOutputTag> outputTags;
	};
	std::string error;
	std::vector<int> importedUids;
	const bool ownScope = !ed_operations.HasOpenScope();
	try
	{
		const auto view = GetRenderGraphView();
		const int currentUid = view.graph ? view.graph->GetObjectID() : 0;
		if (e.target.projectEpoch != view.projectEpoch || e.target.graphUid != currentUid
		    || e.target.revision != view.revision)
			throw std::invalid_argument("Render graph document changed before template application");
		if (!ed_graphTemplateResolver)
			throw std::runtime_error("Plugin template catalog is unavailable");
		const auto source = ed_graphTemplateResolver(e.qualifiedId, true);
		if (!source || (e.catalogGeneration && source->generation != e.catalogGeneration))
			throw std::invalid_argument("Graph template is unavailable or its catalog selection is stale");
		const auto path = TemplateFile(source->packageRoot,
		                                source->sourcePath.lexically_relative(source->packageRoot));
		const auto definition = ReadTemplateJson(path);
		const auto colon = e.qualifiedId.find(':');
		if (colon == std::string::npos)
			throw std::invalid_argument("Graph template ID must be namespace:id");
		const auto nameSpace = e.qualifiedId.substr(0, colon);
		std::map<std::string, std::shared_ptr<ComputeShader>> shaders;
		if (definition.contains("shaders"))
		{
			for (auto it = definition.at("shaders").begin(); it != definition.at("shaders").end(); ++it)
				shaders.emplace(it.key(), PrepareTemplateShader(source->packageRoot,
				                                             ComputeTemplatePath(it.value()), it.key()));
		}
		std::vector<PreparedNode> nodes;
		for (const auto& entry : definition.at("nodes"))
		{
			PreparedNode node;
			node.id = entry.at("id").get<std::string>();
			node.x = entry.value("x", 0.0f);
			node.y = entry.value("y", 0.0f);
			if (node.id.empty() || !std::isfinite(node.x) || !std::isfinite(node.y))
				throw std::invalid_argument("Invalid graph template node ID or position");
			if (entry.contains("template"))
			{
				const auto passId = entry.at("template").get<std::string>();
				if (!passId.starts_with(nameSpace + ":"))
					throw std::invalid_argument("Graph templates can reference passes from their own plugin only");
				const auto passSource = ed_graphTemplateResolver(passId, false);
				if (!passSource || passSource->generation != source->generation)
					throw std::invalid_argument("Referenced pass template is unavailable: " + passId);
				const auto passPath = TemplateFile(passSource->packageRoot,
				    passSource->sourcePath.lexically_relative(passSource->packageRoot));
				const auto pass = ReadTemplateJson(passPath);
				node.kind = pass.value("kind", std::string("CustomComputePass"));
				if (node.kind != "CustomComputePass")
					throw std::invalid_argument("V1 pass templates require CustomComputePass");
				node.shaderKey = passId;
				node.outputTags = TemplateOutputTags(pass);
				if (!shaders.contains(passId))
					shaders.emplace(passId, PrepareTemplateShader(passSource->packageRoot,
					    ComputeTemplatePath(pass.at("shader")), passId));
			}
			else
			{
				node.kind = entry.at("kind").get<std::string>();
				node.shaderKey = entry.value("shader", std::string{});
				node.outputTags = TemplateOutputTags(entry);
				if (!node.shaderKey.empty() && !shaders.contains(node.shaderKey))
					throw std::invalid_argument("Unknown graph-local shader ID: " + node.shaderKey);
			}
			nodes.push_back(std::move(node));
		}
		if (nodes.empty()) throw std::invalid_argument("Graph template has no nodes");
		const auto& edges = definition.at("edges");
		const auto& outputs = definition.at("outputs");
		if (!edges.is_array() || !outputs.is_array())
			throw std::invalid_argument("Graph template edges and outputs must be arrays");

		ed_eventBus.Emit(editor::event::ShaderEditingFinishRequested{});
		if (ownScope) ed_operations.BeginCommandScope("Apply Graph Template");
		std::map<std::string, int> shaderUids;
		for (const auto& [id, shader] : shaders)
		{
			const int uid = PoolShader(*ed_resources, shader, id);
			shaderUids.emplace(id, uid);
			importedUids.push_back(uid);
		}
		if (!currentUid)
			ed_eventBus.Emit(editor::intent::CreateRenderGraph{&error});
		if (error.empty())
		{
			std::vector<std::string> oldNames;
			for (const auto& node : ed_renderManager->GraphData()->nodes)
				oldNames.push_back(node->name);
			for (const auto& name : oldNames)
			{
				ed_eventBus.Emit(editor::intent::RemoveRenderGraphNode{name, &error});
				if (!error.empty()) break;
			}
		}
		for (const auto& node : nodes)
		{
			if (!error.empty()) break;
			std::string created;
			ed_eventBus.Emit(editor::intent::AddRenderGraphNode{
				node.kind, node.id, &created, &error, std::pair{node.x, node.y}});
			if (error.empty() && !node.shaderKey.empty())
				ed_eventBus.Emit(editor::intent::SetRenderGraphShader{
					created, shaderUids.at(node.shaderKey), &error});
			for (const auto& [port, tag] : node.outputTags)
			{
				if (!error.empty()) break;
				ed_eventBus.Emit(editor::intent::SetRenderGraphTag{{created, port}, tag, &error});
			}
		}
		for (const auto& edge : edges)
		{
			if (!error.empty()) break;
			ed_eventBus.Emit(editor::intent::ConnectRenderGraph{
				{edge.at("from").get<std::string>(), edge.at("fromPort").get<std::string>()},
				{edge.at("to").get<std::string>(), edge.at("toPort").get<std::string>()}, &error});
		}
		for (const auto& output : outputs)
		{
			if (!error.empty()) break;
			ed_eventBus.Emit(editor::intent::ConnectRenderGraph{
				{output.at("node").get<std::string>(), output.at("port").get<std::string>()},
				{{}, output.at("name").get<std::string>()}, &error});
		}
		if (error.empty())
		{
			const auto diagnostics = ValidateCPUGraph(*ed_renderManager->GraphData(), ed_renderManager->Defaults());
			if (!diagnostics.empty()) error = diagnostics.front().message;
		}
	}
	catch (const std::exception& failure) { error = failure.what(); }
	if (ownScope)
	{
		const auto commitError = ed_operations.EndCommandScope(error.empty());
		if (error.empty()) error = commitError;
	}
	else if (!error.empty())
		ed_eventBus.Emit(editor::event::OperationRejected{error});
	if (!error.empty())
		for (const int uid : importedUids) ed_renderManager->DiscardCreation(uid);
	if (e.error) *e.error = error;
	else ed_renderManager->SetGraphEditError(error);
}

} // namespace neurus
