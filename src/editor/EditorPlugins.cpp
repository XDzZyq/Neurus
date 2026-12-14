#include "editor/Editor.hpp"

#include "asset/data/RenderGraphData.hpp"
#include "asset/data/RenderGraphNodeData.hpp"
#include "asset/data/ShaderData.hpp"
#include "asset/ResourceType.hpp"
#include "asset/ResourceInputArchive.hpp"
#include "asset/ShaderExportArchive.hpp"
#include "asset/Project.hpp"
#include "asset/AssetStore.hpp"
#include "asset/ResourceImport.hpp"
#include "asset/components/ExportComponent.hpp"
#include "asset/components/ResourceComponent.hpp"
#include "asset/data/render_graph/CPUGraphValidation.hpp"
#include "shader/BuiltInRenderData.hpp"
#include "asset/data/render_graph/RenderGraphRecord.hpp"
#include "core/Log.hpp"
#include "editor/RenderManager.hpp"
#include "editor/events/GraphEvents.hpp"
#include "editor/events/ExportEvents.hpp"
#include "editor/events/OperationEvents.hpp"
#include "editor/events/SceneEvents.hpp"
#include "editor/events/ShaderEvents.hpp"
#include "editor/operations/GraphTopologyOperations.hpp"
#include "editor/operations/ExportOperations.hpp"
#include "plugin/PluginManager.hpp"
#include "shader/ComputeShader.hpp"
#include "shader/RenderShader.hpp"
#include "scene/Scene.hpp"

#include <algorithm>
#include <cmath>
#include <memory>
#include <sstream>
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

struct SourceExport
{
	std::unique_ptr<ResourceManager> resources;
	int uid = 0;
};

SourceExport loadExport(plugin::PluginManager& plugins, std::string_view qualifiedId,
	std::string_view expectedType, std::uint64_t catalogGeneration)
{
	const auto separator = qualifiedId.find(':');
	if (separator == 0 || separator == std::string_view::npos || separator + 1 == qualifiedId.size())
		throw std::invalid_argument("Export ID must be provider:id");
	const auto snapshot = plugins.Snapshot();
	if (catalogGeneration && catalogGeneration != snapshot.generation)
		throw std::invalid_argument("Plugin template selection is stale");
	for (const auto& descriptor : snapshot.plugins)
	{
		if (!descriptor.activeEnabled || descriptor.nameSpace != qualifiedId.substr(0, separator)) continue;
		for (const auto& entry : descriptor.exports)
		{
			if (entry.id != qualifiedId) continue;
			if (entry.type != expectedType && !(expectedType == "shader" &&
				(entry.type == "neurus::ComputeShader" || entry.type == "neurus::RenderShader")))
				throw std::invalid_argument("Plugin export has incompatible type: " + entry.id);
			for (const auto& library : descriptor.libraries)
			{
				if (library.source != entry.source) continue;
				if (!library.document) throw std::runtime_error("Plugin library snapshot is unavailable");
				const auto sourcePath = library.source.generic_u8string();
				const auto document = AssetStore::Open(descriptor.packageRoot).Bind(
					std::string(sourcePath.begin(), sourcePath.end()));
				SourceExport loaded{std::make_unique<ResourceManager>(), entry.uid};
				project::ExportComponent exports(*loaded.resources);
				project::Project project;
				project.Register<project::ResourceComponent>(*loaded.resources);
				project.Register<project::ExportComponent>(exports);
				project.Load(document, *library.document);
				if (std::none_of(exports.Entries().begin(), exports.Entries().end(), [&](const auto& value) {
					return value.uid == entry.uid && value.type == entry.type &&
					       descriptor.nameSpace + ":" + value.id == entry.id;
				})) throw std::runtime_error("Plugin export is absent from its source library: " + entry.id);
				return loaded;
			}
			throw std::runtime_error("Plugin export has no declared source library: " + entry.id);
		}
	}
	throw std::invalid_argument("Plugin export is unavailable: " + std::string(qualifiedId));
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

void Editor::InitializeShaderExportMembership()
{
	ed_eventBus.Subscribe<editor::event::ShaderExportMembershipSetRequested>([this](const auto& e) {
		if (e.present)
		{
			if (ed_resources->Contains(e.uid))
				throw std::runtime_error("Shader export history UID is already present");
			const auto* type = ResourceTypeRegistration::Find(e.type);
			if (!type || (e.type != "neurus::ComputeShader" && e.type != "neurus::RenderShader"))
				throw std::runtime_error("Shader export history has an unknown type");
			const auto store = MaterializeShaderExport(e.archive);
			const auto record = std::make_shared<const std::string>(e.archive.record);
			ed_resources->RegisterDeferred(e.uid, type->type, type->Create, {},
				[this, record, type, store, name = e.name](UID& resource) {
					std::istringstream stream(*record);
					ResourceInputArchive archive(stream, *ed_resources, store);
					type->ReadBody(archive, resource);
					WriteResourceName(resource, name);
					return IsUsableResource(resource);
				});
			try
			{
				ed_resources->SetName(e.uid, e.name);
				if (!ed_resources->Get<ShaderData>(e.uid))
					throw std::runtime_error("Could not restore shader export history UID");
			}
			catch (...)
			{
				ed_resources->Remove(e.uid);
				throw;
			}
		}
		else if (ed_resources->Contains(e.uid))
		{
			const auto before = ed_resources->Size();
			ed_renderManager->DiscardCreation(e.uid);
			if (ed_resources->Size() == before)
				throw std::runtime_error("Cannot remove referenced shader export history UID");
		}
	});
}

void Editor::OnAppendShaderExport(const editor::intent::AppendShaderExport& e)
{
	if (e.createdUid) *e.createdUid = 0;
	std::string error;
	int importedUid = 0;
	const bool ownScope = !ed_operations.HasOpenScope();
	bool scopeStarted = false;
	try
	{
		if (!ed_plugins) throw std::runtime_error("Plugin catalog is not initialized");
		auto source = loadExport(*ed_plugins, e.qualifiedId, "shader", e.catalogGeneration);
		ed_eventBus.Emit(editor::event::ShaderEditingFinishRequested{});
		if (ownScope)
		{
			ed_operations.BeginCommandScope("Append Shader Export");
			scopeStarted = ed_operations.HasOpenScope();
			if (!scopeStarted) throw std::logic_error("Could not open shader append operation scope");
		}
		const auto imported = ImportResources(*ed_resources, *source.resources, source.uid);
		importedUid = imported.rootUid;
		const auto shader = ed_resources->Get<ShaderData>(importedUid);
		if (!shader || imported.uidMap.size() != 1)
			throw std::runtime_error("Imported shader export has an unexpected resource closure");
		const auto* type = ResourceTypeRegistration::Find(typeid(*shader));
		if (!type) throw std::runtime_error("Imported shader export has no registered type");
		ed_operations.Submit(std::make_unique<AppendShaderExportOp>(
			importedUid, type->name, ed_resources->RegisteredName(importedUid),
			CaptureShaderExport(*shader, *type)));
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
		if (importedUid && ed_resources->Contains(importedUid))
			ed_renderManager->DiscardCreation(importedUid);
		NEURUS_ERR("[Editor] Shader export: " << error);
	}
	else if (e.createdUid) *e.createdUid = importedUid;
	if (e.error) *e.error = error;
}

void Editor::OnAddGraphDocumentTemplate(const editor::intent::AddGraphDocumentTemplate& e)
{
	try { requireTemplateTarget(GetRenderGraphView(), e.target, "insertion"); }
	catch (const std::invalid_argument& failure)
	{
		if (e.error) *e.error = failure.what();
		return;
	}
	std::string error;
	std::vector<int> importedUids;
	bool importTracked = false;
	const bool ownScope = !ed_operations.HasOpenScope();
	bool scopeStarted = false;
	std::string createdNode;
	GraphSelectionState originalSelection;
	try
	{
		if (!ed_plugins) throw std::runtime_error("Plugin catalog is not initialized");
		if (!std::isfinite(e.x) || !std::isfinite(e.y))
			throw std::invalid_argument("Graph layout coordinates must be finite");
		auto source = loadExport(*ed_plugins, e.qualifiedId, "neurus::RenderGraphNodeData", e.catalogGeneration);
		const auto sourceDefinition = source.resources->Get<RenderGraphNodeData>(source.uid);
		if (!sourceDefinition) throw std::runtime_error("Plugin node export is unavailable");
		const std::string sourceName = sourceDefinition->name;
		originalSelection = CaptureGraphSelection(GetScene(), ed_renderManager->GraphData().get());
		ed_eventBus.Emit(editor::event::ShaderEditingFinishRequested{});
		if (ownScope)
		{
			ed_operations.BeginCommandScope("Append Plugin Node");
			scopeStarted = ed_operations.HasOpenScope();
			if (!scopeStarted) throw std::logic_error("Could not open plugin node operation scope");
		}
		const auto imported = ImportResources(*ed_resources, *source.resources, source.uid);
		for (const auto& [sourceUid, uid] : imported.uidMap) importedUids.push_back(uid);
		const auto definition = ed_resources->Get<RenderGraphNodeData>(imported.rootUid);
		if (!definition) throw std::runtime_error("Imported plugin node is unavailable");
		const auto view = GetRenderGraphView();
		if (!view.graph) ed_eventBus.Emit(editor::intent::CreateRenderGraph{&error});
		if (error.empty())
		{
			std::string name = e.id.empty() ? sourceName : e.id;
			if (e.id.empty())
				for (int suffix = 2; ed_renderManager->GraphData()->FindNode(name); ++suffix)
					name = sourceName + "_" + std::to_string(suffix);
			project::RenderGraphNodeRecord record;
			record.uid = imported.rootUid;
			record.name = name;
			record.x = e.x;
			record.y = e.y;
			for (const int uid : importedUids)
				ed_eventBus.Emit(editor::event::GraphResourceCreated{uid});
			importTracked = true;
			ed_eventBus.Emit(editor::intent::AddRenderGraphNodeRecord{record, false, false, &error});
			if (error.empty())
			{
				createdNode = name;
				GraphSelectionState selected;
				selected.graphUid = ed_renderManager->GraphData()->GetObjectID();
				selected.selectedNodeUids = {imported.rootUid};
				selected.activeNodeUid = imported.rootUid;
				ed_eventBus.Emit(editor::event::GraphSelectionRestoreRequested{
					selected.selectedUids, selected.activeUid, selected.graphUid,
					selected.selectedNodeUids, selected.activeNodeUid});
				ed_operations.Submit(std::make_unique<GraphSelectionOp>(originalSelection, std::move(selected)));
			}
			if (error.empty())
			{
				const auto problems = ValidateCPUGraph(*ed_renderManager->GraphData(), ed_renderManager->Defaults());
				if (!problems.empty()) error = problems.front().message;
			}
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
			for (int uid : importedUids)
				if (ed_resources->Get<RenderGraphNodeData>(uid)) ed_renderManager->DiscardCreation(uid);
			for (int uid : importedUids)
				if (ed_resources->Contains(uid)) ed_renderManager->DiscardCreation(uid);
		}
		NEURUS_ERR("[Editor] Node export: " << error);
	}
	if (error.empty() && e.createdId) *e.createdId = std::move(createdNode);
	if (e.error) *e.error = error;
	else ed_renderManager->SetGraphEditError(error);
}

void Editor::OnApplyGraphDocumentTemplate(const editor::intent::ApplyGraphDocumentTemplate& e)
{
	try { requireTemplateTarget(GetRenderGraphView(), e.target, "application"); }
	catch (const std::invalid_argument& failure)
	{
		if (e.error) *e.error = failure.what();
		return;
	}
	std::string error;
	std::vector<int> importedUids;
	int importedGraphUid = 0;
	GraphSelectionState originalSelection;
	const bool ownScope = !ed_operations.HasOpenScope();
	bool scopeStarted = false;
	bool importTracked = false;
	try
	{
		if (!ed_plugins) throw std::runtime_error("Plugin catalog is not initialized");
		originalSelection = CaptureGraphSelection(GetScene(), ed_renderManager->GraphData().get());
		auto source = loadExport(*ed_plugins, e.qualifiedId, "neurus::RenderGraphData", e.catalogGeneration);
		const auto sourceGraph = source.resources->Get<RenderGraphData>(source.uid);
		if (!sourceGraph) throw std::invalid_argument("Plugin graph export is unavailable");
		const auto diagnostics = ValidateCPUGraph(*sourceGraph, ed_renderManager->Defaults());
		if (!diagnostics.empty())
			throw std::invalid_argument(diagnostics.front().message);

		ed_eventBus.Emit(editor::event::ShaderEditingFinishRequested{});
		if (ownScope)
		{
			ed_operations.BeginCommandScope("Apply Graph Template");
			scopeStarted = ed_operations.HasOpenScope();
			if (!scopeStarted) throw std::logic_error("Could not open graph template operation scope");
		}
		const auto imported = ImportResources(*ed_resources, *source.resources, source.uid);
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
