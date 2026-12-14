#include "editor/controllers/ExportController.hpp"

#include "asset/components/ExportComponent.hpp"
#include "editor/controllers/ControllerContext.hpp"
#include "editor/controllers/MutationNotify.hpp"
#include "editor/events/ExportEvents.hpp"
#include "editor/operations/ExportOperations.hpp"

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

} // namespace

void ExportController::Init(ControllerContext& ctx)
{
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
