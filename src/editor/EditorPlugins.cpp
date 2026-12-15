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
#include "asset/ReferenceArchive.hpp"
#include "asset/PinnedResourceSession.hpp"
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
	std::shared_ptr<ResourceManager> resources;
	std::shared_ptr<PinnedResourceSession> session;
	int uid = 0;
};

ResourceImportResult importExport(ResourceManager& destination, const SourceExport& source,
	std::string_view qualifiedId)
{
	try { return ImportResources(destination, *source.resources, source.uid); }
	catch (const std::exception& error)
	{
		throw std::runtime_error(std::string(qualifiedId) + " -> " + error.what());
	}
}

std::shared_ptr<PinnedResourceSession> pinnedCatalog(const plugin::CatalogSnapshot& snapshot,
	std::map<std::string, std::string>& exportTypes)
{
	std::vector<PinnedResourceDocument> documents;
	std::vector<PinnedResourceExport> exports;
	for (const auto& descriptor : snapshot.plugins)
	{
		if (!descriptor.activeEnabled) continue;
		for (const auto& library : descriptor.libraries)
		{
			if (!library.document) continue;
			const auto sourcePath = library.source.generic_u8string();
			const auto path = AssetStore::Open(descriptor.packageRoot).Bind(
				std::string(sourcePath.begin(), sourcePath.end()));
			const auto revision = descriptor.nameSpace + ":" + descriptor.version + ":" +
				descriptor.manifestDigest + ":" + std::string(sourcePath.begin(), sourcePath.end());
			documents.push_back({revision, path, library.document});
			for (const auto& entry : descriptor.exports)
				if (entry.source == library.source)
					exports.push_back({entry.id, entry.type, entry.uid, revision});
		}
	}
	auto session = std::make_shared<PinnedResourceSession>(std::move(documents), exports);
	exportTypes.clear();
	for (const auto& entry : exports)
		exportTypes.emplace(entry.qualifiedId, entry.type);
	return session;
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
	ed_eventBus.Subscribe<editor::event::ReferenceMembershipSetRequested>([this](const auto& e) {
		if (e.present) RestoreReference(*ed_resources, e.archive, e.qualifiedId);
		else RemoveReference(*ed_resources, e.archive.rootUid);
	});
	ed_eventBus.Subscribe<editor::event::LocalAssetMembershipSetRequested>([this](const auto& e) {
		if (e.present) RestoreLocalAsset(*ed_resources, e.archive);
		else
		{
			// Scene and active graph membership are editor-owned, not pool records.
			for (const int uid : e.archive.uids)
			{
				if (ed_renderManager->GraphData().id() == uid ||
					(ed_scene && ed_scene->obj_list.contains(uid)))
					throw LocalAssetRemovalBlocked("Cannot remove an active local asset UID " + std::to_string(uid));
			}
			RemoveLocalAsset(*ed_resources, e.archive);
		}
	});
	ed_eventBus.Subscribe<editor::event::ExternalIdentitySetRequested>([this](const auto& e) {
		if (e.restoreDeferred)
		{
			ApplyLocalization(*ed_resources, e.archive, e.qualifiedId, false, false);
			ApplyLocalization(*ed_resources, e.archive, e.qualifiedId, false, true);
		}
		else ApplyLocalization(*ed_resources, e.archive, e.qualifiedId, e.local, false);
	});
}

plugin::CatalogSnapshot Editor::DocumentPluginCatalog() const
{
	if (ed_pinnedCatalog) return *ed_pinnedCatalog;
	return ed_plugins ? ed_plugins->Snapshot() : plugin::CatalogSnapshot{};
}

void Editor::BindPinnedResources()
{
	if (!ed_plugins) return;
	const auto snapshot = ed_plugins->Snapshot();
	std::map<std::string, std::string> exportTypes;
	auto pinned = pinnedCatalog(snapshot, exportTypes);
	// A new scene can precede installation. Bind on the first explicit reference
	// instead of permanently pinning an empty catalog at scene creation.
	if (exportTypes.empty()) return;
	pinned->Bind(*ed_resources);
	ed_pinnedExportTypes = std::move(exportTypes);
	ed_pinnedCatalog = snapshot;
	ed_pinnedResources = std::move(pinned);
}

std::shared_ptr<ResourceManager> Editor::OpenPinnedExport(const std::string& qualifiedId,
	const std::string& expectedType, std::uint64_t catalogGeneration, int& sourceUid)
{
	if (!ed_plugins) throw std::runtime_error("Plugin catalog is not initialized");
	if (catalogGeneration && catalogGeneration != DocumentPluginCatalog().generation)
		throw std::invalid_argument("Plugin template selection is stale");
	if (!ed_pinnedResources) BindPinnedResources();
	if (catalogGeneration && catalogGeneration != DocumentPluginCatalog().generation)
		throw std::invalid_argument("Plugin template selection is stale for this project");
	const auto separator = qualifiedId.find(':');
	if (separator == 0 || separator == std::string::npos || separator + 1 == qualifiedId.size())
		throw std::invalid_argument("Export ID must be provider:id");
	const auto found = ed_pinnedExportTypes.find(qualifiedId);
	if (found == ed_pinnedExportTypes.end())
		throw std::invalid_argument("Plugin export is unavailable: " + qualifiedId);
	const bool shader = found->second == "neurus::ComputeShader" ||
		found->second == "neurus::RenderShader";
	if (found->second != expectedType && !(expectedType == "shader" && shader))
		throw std::invalid_argument("Plugin export has incompatible type: " + qualifiedId);
	const auto opened = ed_pinnedResources->Open(qualifiedId, expectedType);
	sourceUid = opened.uid;
	return opened.resources;
}

void Editor::OnAppendShaderExport(const editor::intent::AppendShaderExport& e)
{
	if (e.createdUid) *e.createdUid = 0;
	std::string error;
	int importedUid = 0;
	std::vector<int> importedUids;
	const bool ownScope = !ed_operations.HasOpenScope();
	bool scopeStarted = false;
	try
	{
		if (!ed_plugins) throw std::runtime_error("Plugin catalog is not initialized");
		int sourceUid = 0;
		auto sourcePool = OpenPinnedExport(e.qualifiedId, "shader", e.catalogGeneration, sourceUid);
		SourceExport source{sourcePool, ed_pinnedResources, sourceUid};
		ed_eventBus.Emit(editor::event::ShaderEditingFinishRequested{});
		if (ownScope)
		{
			ed_operations.BeginCommandScope("Append Shader Export");
			scopeStarted = ed_operations.HasOpenScope();
			if (!scopeStarted) throw std::logic_error("Could not open shader append operation scope");
		}
		const auto imported = importExport(*ed_resources, source, e.qualifiedId);
		importedUid = imported.rootUid;
		importedUids = imported.createdUids;
		const auto shader = ed_resources->Get<ShaderData>(importedUid);
		if (!shader || imported.createdUids.size() != 1)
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
		for (auto it = importedUids.rbegin(); it != importedUids.rend(); ++it)
			if (ed_resources->Contains(*it)) ed_renderManager->DiscardCreation(*it);
		NEURUS_ERR("[Editor] Shader export: " << error);
	}
	else if (e.createdUid) *e.createdUid = importedUid;
	if (e.error) *e.error = error;
}

void Editor::OnReferenceAsset(const editor::intent::ReferenceAsset& e)
{
	if (e.createdUid) *e.createdUid = 0;
	if (e.createdType) e.createdType->clear();
	std::string error;
	int uid = 0;
	std::vector<int> createdUids;
	const bool ownScope = !ed_operations.HasOpenScope();
	bool scopeStarted = false;
	try
	{
		if (!ed_plugins) throw std::runtime_error("Plugin catalog is not initialized");
		if (!ed_pinnedResources) BindPinnedResources();
		const bool shaderOnly = e.expectedType == "shader";
		const auto separator = e.qualifiedId.find(':');
		if (separator == 0 || separator == std::string::npos || separator + 1 == e.qualifiedId.size())
			throw std::invalid_argument("Export ID must be provider:id");
		const auto found = ed_pinnedExportTypes.find(e.qualifiedId);
		if (found == ed_pinnedExportTypes.end())
			throw std::invalid_argument("Plugin export is unavailable: " + e.qualifiedId);
		const auto& type = found->second;
		const bool isShader = type == "neurus::ComputeShader" || type == "neurus::RenderShader";
		if ((shaderOnly && !isShader) ||
			(!e.expectedType.empty() && !shaderOnly && type != e.expectedType))
			throw std::invalid_argument("Plugin export has incompatible type: " + e.qualifiedId);
		const auto opened = ed_pinnedResources->Open(e.qualifiedId, type);
		SourceExport source{opened.resources, ed_pinnedResources, opened.uid};
		const auto resource = source.resources->Get(source.uid);
		if (!resource) throw std::runtime_error("Reference source resource is unavailable");
		const auto* sourceType = ResourceTypeRegistration::Find(typeid(*resource));
		if (!sourceType) throw std::runtime_error("Reference source type is unregistered");
		if (sourceType->name != type)
			throw std::runtime_error("Reference source type changed: " + e.qualifiedId);
		ed_eventBus.Emit(editor::event::ShaderEditingFinishRequested{});
		if (ownScope)
		{
			ed_operations.BeginCommandScope("Reference Asset");
			scopeStarted = ed_operations.HasOpenScope();
			if (!scopeStarted) throw std::logic_error("Could not open reference operation scope");
		}
		const auto imported = importExport(*ed_resources, source, e.qualifiedId);
		uid = imported.rootUid;
		createdUids = imported.createdUids;
		const auto archive = CaptureReference(*ed_resources, uid, createdUids);
		ed_resources->SetExternalIdentity(uid, e.qualifiedId);
		ed_resources->MarkReferenceClosure(uid, e.qualifiedId, createdUids);
		ed_ctx.ops.Submit(std::make_unique<ReferenceAssetOp>(e.qualifiedId, archive));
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
		if (uid && ed_resources->Contains(uid)) ed_renderManager->DiscardCreation(uid);
		for (const int created : createdUids)
			if (ed_resources->Contains(created)) ed_renderManager->DiscardCreation(created);
		NEURUS_ERR("[Editor] Reference asset: " << error);
	}
	else
	{
		if (e.createdUid) *e.createdUid = uid;
		if (e.createdType) *e.createdType = ed_resources->RegisteredTypeName(uid);
	}
	if (e.error) *e.error = error;
}

void Editor::OnAppendAsset(const editor::intent::AppendAsset& e)
{
	if (e.createdUid) *e.createdUid = 0;
	if (e.createdType) e.createdType->clear();
	std::string error;
	int uid = 0;
	std::vector<int> createdUids;
	const bool ownScope = !ed_operations.HasOpenScope();
	bool scopeStarted = false;
	bool importTracked = false;
	try
	{
		if (!ed_plugins) throw std::runtime_error("Plugin catalog is not initialized");
		if (e.catalogGeneration && e.catalogGeneration != DocumentPluginCatalog().generation)
			throw std::invalid_argument("Plugin template selection is stale");
		if (!ed_pinnedResources) BindPinnedResources();
		if (e.catalogGeneration && e.catalogGeneration != DocumentPluginCatalog().generation)
			throw std::invalid_argument("Plugin template selection is stale for this project");
		if (!ed_pinnedResources) throw std::invalid_argument("Plugin export is unavailable: " + e.qualifiedId);
		const auto found = ed_pinnedExportTypes.find(e.qualifiedId);
		if (found == ed_pinnedExportTypes.end())
			throw std::invalid_argument("Plugin export is unavailable: " + e.qualifiedId);
		const auto opened = ed_pinnedResources->Open(e.qualifiedId, found->second);
		SourceExport source{opened.resources, ed_pinnedResources, opened.uid};
		ed_eventBus.Emit(editor::event::ShaderEditingFinishRequested{});
		if (ownScope)
		{
			ed_operations.BeginCommandScope("Append Asset");
			scopeStarted = ed_operations.HasOpenScope();
			if (!scopeStarted) throw std::logic_error("Could not open asset append operation scope");
		}
		const auto imported = importExport(*ed_resources, source, e.qualifiedId);
		uid = imported.rootUid;
		createdUids = imported.createdUids;
		if (ed_resources->RegisteredTypeName(uid) != found->second || !ed_resources->Get(uid))
			throw std::runtime_error("Imported plugin asset has incompatible type");
		const auto archive = CaptureReference(*ed_resources, uid, createdUids);
		ed_ctx.ops.Submit(std::make_unique<AppendAssetOp>(archive));
		importTracked = true;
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
			for (auto it = createdUids.rbegin(); it != createdUids.rend(); ++it)
				if (ed_resources->Contains(*it)) ed_renderManager->DiscardCreation(*it);
		NEURUS_ERR("[Editor] Append asset: " << error);
	}
	else
	{
		if (e.createdUid) *e.createdUid = uid;
		if (e.createdType) *e.createdType = ed_resources->RegisteredTypeName(uid);
	}
	if (e.error) *e.error = error;
}

void Editor::OnMakeLocal(const editor::intent::MakeLocal& e)
{
	std::string error;
	const bool ownScope = !ed_operations.HasOpenScope();
	bool scopeStarted = false;
	bool identityChanged = false;
	bool operationTracked = false;
	bool materialized = false;
	std::string external;
	ReferenceArchive archive;
	bool wasDeferred = false;
	try
	{
		external = ed_resources->ExternalId(e.uid);
		if (external.empty()) throw std::invalid_argument("Asset is not an external reference");
		wasDeferred = !ed_resources->GetLive(e.uid);
		const auto resource = ed_resources->Get(e.uid);
		if (!resource) throw std::runtime_error("External resource is unavailable for localization");
		materialized = wasDeferred;
		archive = CaptureLocalization(*ed_resources, e.uid);
		ed_eventBus.Emit(editor::event::ShaderEditingFinishRequested{});
		if (ownScope)
		{
			ed_operations.BeginCommandScope("Make Local");
			scopeStarted = ed_operations.HasOpenScope();
			if (!scopeStarted) throw std::logic_error("Could not open localization operation scope");
		}
		ed_eventBus.Emit(editor::event::ExternalIdentitySetRequested{e.uid, external, archive, true, false});
		identityChanged = true;
		ed_ctx.ops.Submit(std::make_unique<SetExternalIdentityOp>(e.uid, external, "", archive, wasDeferred));
		operationTracked = true;
	}
	catch (const std::exception& failure)
	{
		error = failure.what();
	}
	if (!error.empty() && identityChanged && !operationTracked)
	{
		try { ed_eventBus.Emit(editor::event::ExternalIdentitySetRequested{
			e.uid, external, archive, false, wasDeferred}); }
		catch (const std::exception& restore) { error += "; identity restoration failed: "; error += restore.what(); }
	}
	else if (!error.empty() && materialized && !identityChanged)
	{
		try { ed_resources->ResetReferenceToDeferred(e.uid); }
		catch (const std::exception& restore) { error += "; deferred restoration failed: "; error += restore.what(); }
	}
	if (scopeStarted)
	{
		const auto commitError = ed_operations.EndCommandScope(error.empty());
		if (error.empty()) error = commitError;
	}
	else if (!ownScope && !error.empty())
		ed_eventBus.Emit(editor::event::OperationRejected{error});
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
		int sourceUid = 0;
		auto sourcePool = OpenPinnedExport(e.qualifiedId, "neurus::RenderGraphNodeData", e.catalogGeneration, sourceUid);
		SourceExport source{sourcePool, ed_pinnedResources, sourceUid};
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
		const auto imported = importExport(*ed_resources, source, e.qualifiedId);
		importedUids = imported.createdUids;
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
			ed_eventBus.Emit(editor::intent::AddRenderGraphNodeRecord{
				record, false, false, &error, importedUids});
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
		int sourceUid = 0;
		auto sourcePool = OpenPinnedExport(e.qualifiedId, "neurus::RenderGraphData", e.catalogGeneration, sourceUid);
		SourceExport source{sourcePool, ed_pinnedResources, sourceUid};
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
		const auto imported = importExport(*ed_resources, source, e.qualifiedId);
		importedGraphUid = imported.rootUid;
		importedUids = imported.createdUids;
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
		bool firstImportedNode = true;
		for (const auto& node : record.nodes)
		{
			if (!error.empty()) break;
			ed_eventBus.Emit(editor::intent::AddRenderGraphNodeRecord{
				node, false, false, &error, firstImportedNode ? importedUids : std::vector<int>{}});
			firstImportedNode = false;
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
