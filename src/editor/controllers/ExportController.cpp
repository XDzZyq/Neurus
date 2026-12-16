#include "editor/controllers/ExportController.hpp"

#include "asset/components/ExportComponent.hpp"
#include "editor/controllers/ControllerContext.hpp"
#include "editor/controllers/MutationNotify.hpp"
#include "editor/events/ExportEvents.hpp"
#include "editor/operations/ExportOperations.hpp"
#include "editor/events/OperationEvents.hpp"
#include "editor/events/ShaderEvents.hpp"
#include "core/Log.hpp"

#include <stdexcept>
#include <utility>

namespace neurus {
namespace {

// ExportComponent is the authoritative validator for names and pooled types.
project::ExportComponent Component(const ControllerContext& ctx, project::ExportState& state)
{
	return ctx.exportComponent(state);
}

void ApplyEntry(const ControllerContext& ctx, const editor::event::ExportEntrySetRequested& e)
{
	auto& entries = ctx.exports().entries;
	if (e.before)
	{
		if (e.index >= entries.size() || entries[e.index] != *e.before)
			throw std::invalid_argument("Export history entry identity changed");
	}
	else if (e.index > entries.size())
		throw std::invalid_argument("Export history insertion index changed");

	project::ExportState checked;
	checked.entries = entries;
	if (e.before) checked.entries.erase(checked.entries.begin() + e.index);
	if (e.after) checked.entries.insert(checked.entries.begin() + e.index, *e.after);
	project::ExportState validated = checked;
	validated.entries.clear();
	auto component = Component(ctx, validated);
	for (const auto& entry : checked.entries)
	{
		component.Mark(entry.uid, entry.id);
		if (validated.entries.back().type != entry.type)
			throw std::invalid_argument("Export target type changed: " + entry.id);
	}
	entries = std::move(validated.entries);
	auto authoritative = Component(ctx, ctx.exports());
	authoritative.BindProtection();
	notify::Mutated(ctx.events);
}

template<class Event, class Edit>
void SubscribeEdit(ControllerContext& ctx, Edit edit)
{
	ctx.events.Subscribe<Event>([&ctx, edit](const Event& request) {
		if (request.error) request.error->clear();
		try { edit(request); }
		catch (const std::exception& failure)
		{
			if (request.error) *request.error = failure.what();
			else throw;
		}
	});
}

void Submit(const ControllerContext& ctx, std::size_t index,
	            std::optional<project::ExportEntry> before, std::optional<project::ExportEntry> after)
{
	if (before == after) return;
	ctx.events.Emit(editor::event::ExportEntrySetRequested{index, before, after});
	ctx.ops.Submit(std::make_unique<SetExportEntryOp>(index, std::move(before), std::move(after)));
}

std::string CloseScope(const ControllerContext& ctx, bool started, bool owned, std::string error)
{
	if (started)
	{
		const auto commitError = ctx.endPluginScope(error.empty());
		if (error.empty()) error = commitError;
	}
	else if (!owned && !error.empty()) ctx.events.Emit(editor::event::OperationRejected{error});
	return error;
}

void ImportAsset(const ControllerContext& ctx, const editor::intent::AppendAsset& e, bool reference)
{
	if (e.createdUid) *e.createdUid = 0;
	if (e.createdType) e.createdType->clear();
	std::string error;
	PluginImport imported;
	bool recorded = false;
	bool submitted = false;
	const bool ownScope = !ctx.hasOpenScope();
	bool started = false;
	const char* label = reference ? "Reference Asset" :
		e.expectedType == "shader" ? "Append Shader Export" : "Append Asset";
	try
	{
		// Resolve pinned type and reference identity before opening a scope.
		const auto source = ctx.openPlugin(e.qualifiedId, e.expectedType, e.catalogGeneration, reference);
		ctx.events.Emit(editor::event::ShaderEditingFinishRequested{});
		if (ownScope)
		{
			started = ctx.beginPluginScope(label);
			if (!started) throw std::logic_error("Could not open asset import operation scope");
		}
		imported = ctx.importPlugin(source, e.qualifiedId, reference);
		if (reference)
		{
			auto op = std::make_unique<ReferenceAssetOp>(e.qualifiedId, imported.archive);
			submitted = true;
			ctx.ops.Submit(std::move(op));
		}
		else
		{
			auto op = std::make_unique<AppendAssetOp>(imported.archive, true, label);
			submitted = true;
			ctx.ops.Submit(std::move(op));
		}
		recorded = true;
	}
	catch (const std::exception& failure) { error = failure.what(); }
	error = CloseScope(ctx, started, ownScope, std::move(error));
	if (!error.empty())
	{
		if (!recorded && !submitted && imported.archive.rootUid)
			ctx.discardPluginImport(imported.archive);
		NEURUS_ERR("[Editor] " << label << ": " << error);
	}
	else
	{
		if (e.createdUid) *e.createdUid = imported.archive.rootUid;
		if (e.createdType) *e.createdType = std::move(imported.type);
	}
	if (e.error) *e.error = error;
}

void MakeLocal(const ControllerContext& ctx, const editor::intent::MakeLocal& e)
{
	std::string error;
	const bool ownScope = !ctx.hasOpenScope();
	bool started = false, changed = false, recorded = false;
	PluginLocalization local;
	bool prepared = false;
	try
	{
		local = ctx.preparePluginLocalization(e.uid);
		prepared = true;
		ctx.events.Emit(editor::event::ShaderEditingFinishRequested{});
		if (ownScope)
		{
			started = ctx.beginPluginScope("Make Local");
			if (!started) throw std::logic_error("Could not open localization operation scope");
		}
		ctx.events.Emit(editor::event::ExternalIdentitySetRequested{e.uid, local.external, local.archive, true, false});
		changed = true;
		ctx.ops.Submit(std::make_unique<SetExternalIdentityOp>(
			e.uid, local.external, "", local.archive, local.wasDeferred));
		recorded = true;
	}
	catch (const std::exception& failure) { error = failure.what(); }
	if (!error.empty() && changed && !recorded)
	{
		try { ctx.events.Emit(editor::event::ExternalIdentitySetRequested{
			e.uid, local.external, local.archive, false, local.wasDeferred}); }
		catch (const std::exception& restore) { error += "; identity restoration failed: "; error += restore.what(); }
	}
	else if (!error.empty() && prepared && local.wasDeferred && !changed)
	{
		try { ctx.resetPluginDeferred(e.uid); }
		catch (const std::exception& restore) { error += "; deferred restoration failed: "; error += restore.what(); }
	}
	error = CloseScope(ctx, started, ownScope, std::move(error));
	if (e.error) *e.error = error;
}

} // namespace

void ExportController::Init(ControllerContext& ctx)
{
	ctx.events.Subscribe<editor::intent::AppendShaderExport>([&ctx](const auto& e) {
		ImportAsset(ctx, {e.qualifiedId, e.catalogGeneration, e.createdUid, e.error, nullptr, "shader"}, false);
	});
	ctx.events.Subscribe<editor::intent::AppendAsset>([&ctx](const auto& e) { ImportAsset(ctx, e, false); });
	ctx.events.Subscribe<editor::intent::ReferenceAsset>([&ctx](const auto& e) {
		ImportAsset(ctx, {e.qualifiedId, 0, e.createdUid, e.error, e.createdType, e.expectedType}, true);
	});
	ctx.events.Subscribe<editor::intent::MakeLocal>([&ctx](const auto& e) { MakeLocal(ctx, e); });
	ctx.events.Subscribe<editor::event::ExportEntrySetRequested>([&ctx](const auto& e) { ApplyEntry(ctx, e); });
	SubscribeEdit<editor::intent::MarkExport>(ctx, [&ctx](const auto& e) {
		project::ExportState checked = ctx.exports();
		auto component = Component(ctx, checked);
		component.Mark(e.uid, e.id);
		Submit(ctx, ctx.exports().entries.size(), {}, checked.entries.back());
	});
	SubscribeEdit<editor::intent::UnmarkExport>(ctx, [&ctx](const auto& e) {
		project::ExportState checked = ctx.exports();
		auto component = Component(ctx, checked);
		if (!component.Unmark(e.id)) throw std::invalid_argument("Missing export ID: " + e.id);
		const auto& entries = ctx.exports().entries;
		for (std::size_t i = 0; i < entries.size(); ++i)
			if (i >= checked.entries.size() || entries[i] != checked.entries[i])
			{
				Submit(ctx, i, entries[i], {});
				return;
			}
	});
	SubscribeEdit<editor::intent::RetargetExport>(ctx, [&ctx](const auto& e) {
		project::ExportState checked = ctx.exports();
		auto component = Component(ctx, checked);
		component.Retarget(e.id, e.uid);
		const auto& entries = ctx.exports().entries;
		for (std::size_t i = 0; i < entries.size(); ++i)
			if (entries[i] != checked.entries[i])
			{
				Submit(ctx, i, entries[i], checked.entries[i]);
				return;
			}
	});
}

} // namespace neurus
