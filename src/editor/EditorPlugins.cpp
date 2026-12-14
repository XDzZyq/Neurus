#include "editor/Editor.hpp"

#include "asset/data/RenderGraphData.hpp"
#include "asset/data/RenderGraphNodeData.hpp"
#include "asset/Project.hpp"
#include "asset/AssetStore.hpp"
#include "asset/ResourceImport.hpp"
#include "asset/ResourcePoolLoader.hpp"
#include "asset/components/GraphComponent.hpp"
#include "asset/data/render_graph/CPUGraphValidation.hpp"
#include "asset/data/render_graph/GraphTemplate.hpp"
#include "asset/data/render_graph/RenderGraphRecord.hpp"
#include "core/Log.hpp"
#include "editor/RenderManager.hpp"
#include "editor/events/GraphEvents.hpp"
#include "editor/events/OperationEvents.hpp"
#include "editor/events/SceneEvents.hpp"
#include "editor/events/ShaderEvents.hpp"
#include "editor/operations/GraphTopologyOperations.hpp"
#include "plugin/PluginManager.hpp"
#include "shader/BuiltInRenderData.hpp"
#include "shader/ComputeShader.hpp"
#include "shader/ShaderParser.hpp"
#include "scene/Scene.hpp"

#include <algorithm>
#include <cmath>
#include <memory>
#include <map>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace neurus
{
namespace
{

GraphSelectionState CaptureGraphSelection(const Scene& scene, const RenderGraphData* graph)
{
	GraphSelectionState state;
	SnapshotSelectionUids(scene.selections, state.selectedUids, state.activeUid);
	if (!graph) return state;
	state.graphUid = graph->GetObjectID();
	for (const auto& name : graph->selections.GetSelectedList())
		if (const auto* node = graph->FindNode(name))
			state.selectedNodeUids.push_back(graph->NodeUid(*node));
	if (const auto* active = graph->FindNode(graph->selections.GetActiveObject()))
		state.activeNodeUid = graph->NodeUid(*active);
	return state;
}

std::shared_ptr<ComputeShader> prepareShader(const std::string& source, const std::string& name)
{
	auto shader = std::make_shared<ComputeShader>(name);
	auto& unit = shader->GetStage(ShaderType::COMPUTE);
	unit.code = source;
	unit.path.clear(); // The project retains the full editable source, without a plugin-store dependency.
	unit.parsed = ShaderParser::ParseShaderStructure(source);
	if (unit.parsed.IsEmpty() || !unit.parsed.ast.error.empty() || !shader->CompileToSpv())
		throw std::invalid_argument("Could not compile template shader '" + name + "': " + unit.compileError);
	return shader;
}

int poolShader(ResourceManager& resources, const std::shared_ptr<ShaderData>& shader, const std::string& name)
{
	const int uid = resources.Register(shader);
	const std::string unique = resources.SetName(uid, name);
	shader->SetName(unique.empty() ? name : unique);
	return uid;
}

project::PreparedPassTemplate preparePassTemplate(plugin::PluginManager& plugins,
	std::string_view qualifiedId, std::uint64_t catalogGeneration)
{
	plugins.Refresh();
	const auto separator = qualifiedId.find(':');
	if (separator == 0 || separator == std::string_view::npos || separator + 1 == qualifiedId.size())
		throw std::invalid_argument("Pass template ID must be provider:id");
	if (catalogGeneration && catalogGeneration != plugins.Snapshot().generation)
		throw std::invalid_argument("Plugin template selection is stale");
	const auto resolved = plugins.Find(std::string(qualifiedId.substr(0, separator)),
		plugin::ContributionKind::Pass, std::string(qualifiedId.substr(separator + 1)));
	if (!resolved) throw std::invalid_argument("Plugin pass template is unavailable");
	const auto source = plugin::PluginManager::ResolveAssetPath(
		resolved->plugin.packageRoot, resolved->contribution.source);
	return project::LoadPassTemplate({resolved->plugin.packageRoot, source}, std::string(qualifiedId));
}

struct SourceGraph
{
	std::unique_ptr<ResourceManager> resources;
	ResourceRef<RenderGraphData> graph;
};

std::unique_ptr<SourceGraph> loadGraphTemplate(plugin::PluginManager& plugins,
	std::string_view qualifiedId, std::uint64_t catalogGeneration)
{
	plugins.Refresh();
	const auto separator = qualifiedId.find(':');
	if (separator == 0 || separator == std::string_view::npos || separator + 1 == qualifiedId.size())
		throw std::invalid_argument("Graph template ID must be provider:id");
	const auto generation = plugins.Snapshot().generation;
	if (catalogGeneration && catalogGeneration != generation)
		throw std::invalid_argument("Plugin template selection is stale");
	const auto resolved = plugins.Find(std::string(qualifiedId.substr(0, separator)),
		plugin::ContributionKind::RenderGraph, std::string(qualifiedId.substr(separator + 1)));
	if (!resolved) throw std::invalid_argument("Plugin graph template is unavailable");
	const auto sourcePath = resolved->contribution.source.generic_u8string();
	const auto document = AssetStore::Open(resolved->plugin.packageRoot).Bind(
		std::string(sourcePath.begin(), sourcePath.end()));
	auto loaded = std::make_unique<SourceGraph>();
	loaded->resources = LoadResourcePool(document);
	std::vector<std::string> diagnostics;
	project::Project project;
	project.Register<project::GraphComponent>(loaded->graph, *loaded->resources, diagnostics);
	project.Load(document);
	if (!diagnostics.empty() || !loaded->graph)
		throw std::invalid_argument(diagnostics.empty() ? "Plugin project has no selected render graph"
			: diagnostics.front());
	return loaded;
}

void requireTemplateTarget(const RenderGraphView& view, const GraphDocumentTarget& target,
	                       const char* action)
{
	if (target.projectEpoch != view.projectEpoch
	    || target.graphUid != (view.graph ? view.graph->GetObjectID() : 0)
	    || target.revision != view.revision)
		throw std::invalid_argument(std::string("Render graph document changed before template ") + action);
}

} // namespace

void Editor::OnAddGraphDocumentTemplate(const editor::intent::AddGraphDocumentTemplate& e)
{
	try
	{
		requireTemplateTarget(GetRenderGraphView(), e.target, "insertion");
		if (!ed_plugins) throw std::runtime_error("Plugin catalog is not initialized");
		auto prepared = std::make_shared<const project::PreparedPassTemplate>(
			preparePassTemplate(*ed_plugins, e.qualifiedId, e.catalogGeneration));
		OnAddPreparedPassTemplate({e.target, std::move(prepared), e.id, e.x, e.y, e.createdId, e.error});
	}
	catch (const std::exception& failure)
	{
		NEURUS_ERR("[Editor] Pass template: " << failure.what());
		if (e.error) *e.error = failure.what();
		else
		{
			const auto view = GetRenderGraphView();
			if (e.target.projectEpoch == view.projectEpoch
			    && e.target.graphUid == (view.graph ? view.graph->GetObjectID() : 0))
				ed_renderManager->SetGraphEditError(failure.what());
		}
	}
}

void Editor::OnAddPreparedPassTemplate(const editor::intent::AddPreparedPassTemplate& e)
{
	std::string error;
	int importedUid = 0;
	std::string createdNode;
	const bool ownScope = !ed_operations.HasOpenScope();
	bool scopeStarted = false;
	bool importTracked = false;
	try
	{
		const auto view = GetRenderGraphView();
		const int currentUid = view.graph ? view.graph->GetObjectID() : 0;
		if (e.target.projectEpoch != view.projectEpoch || e.target.graphUid != currentUid
		    || e.target.revision != view.revision)
			throw std::invalid_argument("Render graph document changed before template insertion");
		if (!e.prepared)
			throw std::invalid_argument("Pass template has no prepared asset data");
		if (!std::isfinite(e.x) || !std::isfinite(e.y))
			throw std::invalid_argument("Graph layout coordinates must be finite");
		auto shader = prepareShader(e.prepared->computeSource, e.prepared->qualifiedId);
		ResourceManager sourcePool;
		const int sourceUid = poolShader(sourcePool, shader, e.prepared->qualifiedId);

		ed_eventBus.Emit(editor::event::ShaderEditingFinishRequested{});
		if (ownScope)
		{
			ed_operations.BeginCommandScope("Add Pass Template");
			scopeStarted = ed_operations.HasOpenScope();
			if (!scopeStarted) throw std::logic_error("Could not open pass template operation scope");
		}
		importedUid = ImportResources(*ed_resources, sourcePool, sourceUid).rootUid;
		ed_eventBus.Emit(editor::event::GraphResourceCreated{importedUid});
		importTracked = true;
		std::string node;
		if (!currentUid)
			ed_eventBus.Emit(editor::intent::CreateRenderGraph{&error});
		if (error.empty())
		{
			std::string desired = e.id;
			if (desired.empty())
			{
				const auto& base = e.prepared->defaultId;
				desired = base;
				for (int suffix = 2; ed_renderManager->GraphData()->FindNode(desired); ++suffix)
					desired = base + "_" + std::to_string(suffix);
			}
			ed_eventBus.Emit(editor::intent::AddRenderGraphNode{
				e.prepared->kind, desired, &node, &error, std::pair{e.x, e.y}});
		}
		if (error.empty())
			ed_eventBus.Emit(editor::intent::SetRenderGraphShader{node, importedUid, &error});
		for (const auto& [port, tag] : e.prepared->outputTags)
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
			createdNode = node;
			ed_eventBus.Emit(editor::event::GraphNodeSelectionRequested{
				ed_renderManager->GraphData()->GetObjectID(), node});
		}
	}
	catch (const std::exception& failure) { error = failure.what(); }
	if (scopeStarted)
	{
		const auto commitError = ed_operations.EndCommandScope(error.empty());
		if (error.empty()) error = commitError;
	}
	else if (!error.empty())
		ed_eventBus.Emit(editor::event::OperationRejected{error});
	if (!error.empty() && importedUid && !importTracked)
		ed_renderManager->DiscardCreation(importedUid);
	if (error.empty() && e.createdId) *e.createdId = std::move(createdNode);
	if (e.error) *e.error = error;
	else ed_renderManager->SetGraphEditError(error);
}

void Editor::OnApplyGraphDocumentTemplate(const editor::intent::ApplyGraphDocumentTemplate& e)
{
	std::string error;
	std::vector<int> importedUids;
	int importedGraphUid = 0;
	GraphSelectionState originalSelection;
	const bool ownScope = !ed_operations.HasOpenScope();
	bool scopeStarted = false;
	bool importTracked = false;
	try
	{
		requireTemplateTarget(GetRenderGraphView(), e.target, "application");
		if (!ed_plugins) throw std::runtime_error("Plugin catalog is not initialized");
		originalSelection = CaptureGraphSelection(GetScene(), ed_renderManager->GraphData().get());
		auto source = loadGraphTemplate(*ed_plugins, e.qualifiedId, e.catalogGeneration);
		const auto diagnostics = ValidateCPUGraph(*source->graph, ed_renderManager->Defaults());
		if (!diagnostics.empty())
			throw std::invalid_argument(diagnostics.front().message);

		ed_eventBus.Emit(editor::event::ShaderEditingFinishRequested{});
		if (ownScope)
		{
			ed_operations.BeginCommandScope("Apply Graph Template");
			scopeStarted = ed_operations.HasOpenScope();
			if (!scopeStarted) throw std::logic_error("Could not open graph template operation scope");
		}
		const auto imported = ImportResources(*ed_resources, *source->resources, source->graph.id());
		importedGraphUid = imported.rootUid;
		for (const auto& [sourceUid, destinationUid] : imported.uidMap)
			importedUids.push_back(destinationUid);
		const auto importedGraph = ed_resources->Get<RenderGraphData>(imported.rootUid);
		if (!importedGraph) throw std::invalid_argument("Imported plugin graph is unavailable");
		const auto record = project::ToRecord(*importedGraph);
		std::map<int, std::string> importedNames;
		for (const auto& node : record.nodes)
			importedNames.emplace(node.uid, node.name);
		// The imported graph claims its definitions until its membership is released.
		// Transfer only the definitions: the destination graph keeps its own UID.
		while (!importedGraph->nodes.empty())
			importedGraph->RemoveNode(importedGraph->nodes.back().get());
		ed_resources->Remove(imported.rootUid);
		for (const int uid : importedUids)
			if (uid != imported.rootUid)
				ed_eventBus.Emit(editor::event::GraphResourceCreated{uid});
		importTracked = true;
		const auto view = GetRenderGraphView();
		if (!view.graph)
			ed_eventBus.Emit(editor::intent::CreateRenderGraph{&error});
		if (error.empty())
		{
			GraphSelectionState cleared;
			cleared.graphUid = ed_renderManager->GraphData()->GetObjectID();
			ed_eventBus.Emit(editor::event::GraphSelectionRestoreRequested{
				cleared.selectedUids, cleared.activeUid, cleared.graphUid,
				cleared.selectedNodeUids, cleared.activeNodeUid});
			ed_operations.Submit(std::make_unique<GraphSelectionOp>(originalSelection, cleared));
		}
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
		for (const auto& node : record.nodes)
		{
			if (!error.empty()) break;
			ed_eventBus.Emit(editor::intent::AddRenderGraphNodeRecord{
				node, false, false, &error});
		}
		for (const auto& edge : record.edges)
		{
			if (!error.empty()) break;
			ed_eventBus.Emit(editor::intent::ConnectRenderGraph{
				{importedNames.at(edge.from), edge.fromPort}, {importedNames.at(edge.to), edge.toPort}, &error});
		}
		for (const auto& output : record.outputs)
		{
			if (!error.empty()) break;
			ed_eventBus.Emit(editor::intent::ConnectRenderGraph{
				{importedNames.at(output.node), output.port}, {{}, output.name}, &error});
		}
		if (error.empty())
		{
			GraphSelectionState cleared;
			cleared.graphUid = ed_renderManager->GraphData()->GetObjectID();
			GraphSelectionState selected;
			selected.graphUid = cleared.graphUid;
			selected.selectedNodeUids = record.selectedNodes;
			selected.activeNodeUid = record.activeNode;
			ed_eventBus.Emit(editor::event::GraphSelectionRestoreRequested{
				selected.selectedUids, selected.activeUid, selected.graphUid,
				selected.selectedNodeUids, selected.activeNodeUid});
			ed_operations.Submit(std::make_unique<GraphSelectionOp>(std::move(cleared), std::move(selected)));
		}
		if (error.empty())
		{
			const auto problems = ValidateCPUGraph(*ed_renderManager->GraphData(), ed_renderManager->Defaults());
			if (!problems.empty()) error = problems.front().message;
		}
	}
	catch (const std::exception& failure) { error = failure.what(); }
	if (scopeStarted)
	{
		const auto commitError = ed_operations.EndCommandScope(error.empty());
		if (error.empty()) error = commitError;
	}
	else if (!ownScope && !error.empty())
		ed_eventBus.Emit(editor::event::OperationRejected{error});
	if (!error.empty())
	{
		if (!importTracked)
		{
			// The temporary graph has already been removed. Release imported
			// definitions before their shared shader regardless of source UID order.
			for (const int uid : importedUids)
				if (ed_resources->Get<RenderGraphNodeData>(uid)) ed_renderManager->DiscardCreation(uid);
			for (const int uid : importedUids)
				if (uid != importedGraphUid && ed_resources->Contains(uid))
					ed_renderManager->DiscardCreation(uid);
		}
		NEURUS_ERR("[Editor] Graph template: " << error);
	}
	if (e.error) *e.error = error;
	else
	{
		const auto view = GetRenderGraphView();
		if (e.target.projectEpoch == view.projectEpoch
		    && (error.empty() || e.target.graphUid == (view.graph ? view.graph->GetObjectID() : 0)))
			ed_renderManager->SetGraphEditError(error);
	}
}

} // namespace neurus
