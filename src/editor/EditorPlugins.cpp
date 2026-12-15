#include "editor/Editor.hpp"
#include "editor/PluginResources.hpp"

#include "asset/data/RenderGraphData.hpp"
#include "asset/data/RenderGraphNodeData.hpp"
#include "asset/data/ShaderData.hpp"
#include "asset/ResourceType.hpp"
#include "asset/Project.hpp"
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
#include "plugin/PluginManager.hpp"
#include "scene/Scene.hpp"

#include <algorithm>
#include <cmath>
#include <iterator>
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

ResourceImportResult importExport(ResourceManager& destination, const PluginSource& source,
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
			const auto revision = PluginLibraryRevision(descriptor, library);
			documents.push_back(PluginLibraryDocument(descriptor, library, revision));
			auto libraryExports = PluginLibraryExports(descriptor, library, revision);
			exports.insert(exports.end(), std::make_move_iterator(libraryExports.begin()),
				std::make_move_iterator(libraryExports.end()));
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

// Scope completion is shared by asset and template imports. A caller-owned
// scope must be rejected rather than closed by the nested action.
std::string finishImportScope(OperationManager& operations, IEventQueue& events,
	bool scopeStarted, bool ownScope, std::string error)
{
	if (scopeStarted)
	{
		const auto commitError = operations.EndCommandScope(error.empty());
		if (error.empty()) error = commitError;
	}
	else if (!ownScope && !error.empty())
		events.Emit(editor::event::OperationRejected{error});
	return error;
}

} // namespace

void Editor::InitializeAssetMembership()
{
	ed_ctx.hasOpenScope = [this] { return ed_operations.HasOpenScope(); };
	ed_ctx.beginPluginScope = [this](const std::string& label) {
		ed_operations.BeginCommandScope(label);
		return ed_operations.HasOpenScope();
	};
	ed_ctx.endPluginScope = [this](bool success) { return ed_operations.EndCommandScope(success); };
	ed_ctx.discardPluginImport = [this](const ReferenceArchive& archive) {
		// Definitions can own shaders with lower UIDs. Drop dependents first.
		for (const int uid : archive.uids)
			if (ed_resources->Get<RenderGraphNodeData>(uid)) ed_renderManager->DiscardCreation(uid);
		for (auto it = archive.uids.rbegin(); it != archive.uids.rend(); ++it)
			if (ed_resources->Contains(*it)) ed_renderManager->DiscardCreation(*it);
	};
	ed_ctx.openPlugin = [this](const std::string& id, const std::string& expected,
		std::uint64_t generation, bool reference) {
		int sourceUid = 0;
		std::string type;
		auto pool = OpenPinnedExport(id, expected, generation, sourceUid, &type);
		PluginSource source{std::move(pool), ed_pinnedResources, sourceUid, std::move(type)};
		if (reference)
		{
			const auto resource = source.resources->Get(source.uid);
			if (!resource) throw std::runtime_error("Reference source resource is unavailable");
			const auto* registered = ResourceTypeRegistration::Find(typeid(*resource));
			if (!registered) throw std::runtime_error("Reference source type is unregistered");
			if (registered->name != source.type)
				throw std::runtime_error("Reference source type changed: " + id);
		}
		return source;
	};
	ed_ctx.importPlugin = [this](const PluginSource& source, const std::string& id, bool reference) {
		const auto imported = importExport(*ed_resources, source, id);
		ReferenceArchive archive;
		archive.rootUid = imported.rootUid;
		archive.uids = imported.createdUids;
		try
		{
			if (ed_resources->RegisteredTypeName(imported.rootUid) != source.type || !ed_resources->Get(imported.rootUid))
				throw std::runtime_error("Imported plugin asset has incompatible type");
			archive = CaptureReference(*ed_resources, imported.rootUid, imported.createdUids);
			if (reference)
			{
				ed_resources->SetExternalIdentity(imported.rootUid, id);
				ed_resources->MarkReferenceClosure(imported.rootUid, id, imported.createdUids);
			}
		}
		catch (...)
		{
			ed_ctx.discardPluginImport(archive);
			throw;
		}
		return PluginImport{std::move(archive), source.type};
	};
	ed_ctx.preparePluginLocalization = [this](int uid) {
		PluginLocalization result;
		result.external = ed_resources->ExternalId(uid);
		if (result.external.empty()) throw std::invalid_argument("Asset is not an external reference");
		result.wasDeferred = !ed_resources->GetLive(uid);
		const auto resource = ed_resources->Get(uid);
		if (!resource) throw std::runtime_error("External resource is unavailable for localization");
		try { result.archive = CaptureLocalization(*ed_resources, uid); }
		catch (...)
		{
			if (result.wasDeferred) ed_resources->ResetReferenceToDeferred(uid);
			throw;
		}
		return result;
	};
	ed_ctx.resetPluginDeferred = [this](int uid) { ed_resources->ResetReferenceToDeferred(uid); };
	ed_eventBus.Subscribe<editor::event::ReferenceMembershipSetRequested>([this](const auto& e) {
		if (e.present) RestoreReference(*ed_resources, e.archive, e.qualifiedId);
		else
		{
			if (ed_resources->ExternalId(e.archive.rootUid) != e.qualifiedId)
				throw LocalAssetRemovalBlocked("Reference root identity changed before removal");
			for (const int uid : e.archive.uids)
				if (ed_renderManager->GraphData().id() == uid ||
				    (ed_scene && ed_scene->obj_list.contains(uid)))
					throw LocalAssetRemovalBlocked("Cannot remove an active reference UID " + std::to_string(uid));
			RemoveReference(*ed_resources, e.archive.rootUid);
		}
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
	const std::string& expectedType, std::uint64_t catalogGeneration, int& sourceUid,
	std::string* actualType)
{
	if (!ed_plugins) throw std::runtime_error("Plugin catalog is not initialized");
	if (catalogGeneration && catalogGeneration != DocumentPluginCatalog().generation)
		throw std::invalid_argument("Plugin template selection is stale");
	if (!ed_pinnedResources) BindPinnedResources();
	if (catalogGeneration && catalogGeneration != DocumentPluginCatalog().generation)
		throw std::invalid_argument("Plugin template selection is stale for this project");
	if (!ed_pinnedResources) throw std::invalid_argument("Plugin export is unavailable: " + qualifiedId);
	const auto separator = qualifiedId.find(':');
	if (separator == 0 || separator == std::string::npos || separator + 1 == qualifiedId.size())
		throw std::invalid_argument("Export ID must be provider:id");
	const auto found = ed_pinnedExportTypes.find(qualifiedId);
	if (found == ed_pinnedExportTypes.end())
		throw std::invalid_argument("Plugin export is unavailable: " + qualifiedId);
	const bool shader = found->second == "neurus::ComputeShader" ||
		found->second == "neurus::RenderShader";
	if ((!expectedType.empty() && found->second != expectedType) && !(expectedType == "shader" && shader))
		throw std::invalid_argument("Plugin export has incompatible type: " + qualifiedId);
	if (actualType) *actualType = found->second;
	const auto opened = ed_pinnedResources->Open(qualifiedId, found->second);
	sourceUid = opened.uid;
	return opened.resources;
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
		PluginSource source{sourcePool, ed_pinnedResources, sourceUid};
		const auto sourceDefinition = source.resources->Get<RenderGraphNodeData>(source.uid);
		if (!sourceDefinition) throw std::runtime_error("Plugin node export is unavailable");
		const std::string sourceName = sourceDefinition->name;
		ed_eventBus.Emit(editor::event::GraphTemplateSelectionCaptureRequested{originalSelection});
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
				ed_eventBus.Emit(editor::event::GraphTemplateNodeSelectionRequested{
					imported.rootUid, originalSelection, &error});
			}
		}
	}
	catch (const std::exception& failure) { error = failure.what(); }
	error = finishImportScope(ed_operations, ed_eventBus, scopeStarted, ownScope, std::move(error));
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
		int sourceUid = 0;
		auto sourcePool = OpenPinnedExport(e.qualifiedId, "neurus::RenderGraphData", e.catalogGeneration, sourceUid);
		PluginSource source{sourcePool, ed_pinnedResources, sourceUid};
		const auto sourceGraph = source.resources->Get<RenderGraphData>(source.uid);
		if (!sourceGraph) throw std::invalid_argument("Plugin graph export is unavailable");
		ed_eventBus.Emit(editor::event::GraphTemplateSelectionCaptureRequested{originalSelection});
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
		// The imported graph claims its definitions until its membership is released.
		// Transfer only the definitions: the destination graph keeps its own UID.
		while (!importedGraph->nodes.empty())
			importedGraph->RemoveNode(importedGraph->nodes.back().get());
		ed_resources->Remove(imported.rootUid);
		importTracked = true;
		ed_eventBus.Emit(editor::event::GraphTemplateReplaceRequested{record, importedUids, originalSelection, &error});
	}
	catch (const std::exception& failure) { error = failure.what(); }
	error = finishImportScope(ed_operations, ed_eventBus, scopeStarted, ownScope, std::move(error));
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
