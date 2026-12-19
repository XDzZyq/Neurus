#include "editor/controllers/GraphEditController.hpp"

#include "asset/data/ShaderData.hpp"
#include "asset/data/RenderGraphData.hpp"
#include "asset/data/RenderGraphNodeData.hpp"
#include "asset/data/render_graph/CPUGraphValidation.hpp"
#include "core/Log.hpp"
#include "editor/RenderManager.hpp"
#include "editor/controllers/ControllerContext.hpp"
#include "editor/controllers/MutationNotify.hpp"
#include "editor/events/GraphEvents.hpp"
#include "editor/events/OperationEvents.hpp"
#include "editor/events/ShaderEvents.hpp"
#include "editor/operations/PassShaderStageOperation.hpp"
#include "shader/BuiltInRenderData.hpp"
#include "shader/NeuralShader.hpp"

#include <algorithm>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace neurus {
namespace {

std::vector<CPUGraphDiagnostic> Diagnostics(const RenderManager& render, bool requireCompiled)
{
	auto diagnostics = render.Diagnostics();
	if (!requireCompiled) return diagnostics;
	for (const auto& node : render.Graph().nodes)
	{
		const auto* pass = node->data.Pass();
		if (!pass || !pass->shader) continue;
		for (const auto stage : {ShaderType::VERTEX, ShaderType::FRAGMENT, ShaderType::COMPUTE, ShaderType::GEOMETRY})
			if (const auto* unit = pass->shader->FindStage(stage); unit && unit->compileDirty)
				diagnostics.push_back({node->name, ShaderData::TypeToString(stage),
					"Shader source has uncompiled edits; call compile() before publishing"});
		if (const auto* neural = dynamic_cast<const NeuralShader*>(pass->shader.get());
		    neural && neural->HasCompiledProgram() && neural->IsCompileDirty())
			diagnostics.push_back({node->name, ShaderData::TypeToString(ShaderType::NEURAL),
				"Shader source has uncompiled edits; call compile() before publishing"});
	}
	return diagnostics;
}

bool IsNeuralDraftDiagnostic(const CPUGraphDiagnostic& diagnostic)
{
	if (diagnostic.message.starts_with("neural input")) return true;
	static constexpr std::string_view kDraftMessages[] = {
		"input port is no longer declared",
		"output port is no longer declared",
		"socket differs from declared input role",
		"socket differs from declared output role",
		"declared input port has no socket",
		"declared output port has no socket",
		"input port is not connected and is not external",
		"CameraUBO input requires a Camera node output",
		"CameraUBO output cannot supply an image or shadow input",
	};
	return std::ranges::any_of(kDraftMessages, [&](const std::string_view message) {
		return diagnostic.message == message;
	});
}

// Interactive edits may wire a dynamic interface before its compiled artifact
// matches the graph. RenderManager still validates publication independently.
void AllowDraftDiagnostics(const RenderManager& render, std::vector<CPUGraphDiagnostic>& diagnostics,
                           const std::set<int>& artifactShaders,
                           const std::set<int>& assignedNeuralShaders, bool allowCustom)
{
	for (const auto& node : render.Graph().nodes)
	{
		const auto* pass = node->data.Pass();
		if (!pass || !pass->shader) continue;
		const bool custom = node->data.Kind() == "CustomComputePass";
		const bool neural = node->data.Kind() == "NeuralPass";
		if (!custom && !neural) continue;
		if (custom)
		{
			if (!allowCustom) continue;
			try
			{
				ValidatePassShader(node->data.Kind(), *pass->shader, render.Defaults());
			}
			catch (const std::invalid_argument& failure)
			{
				NEURUS_LOG("[GraphEditController] Keeping custom shader draft while editing connections: " << failure.what());
				std::erase_if(diagnostics, [&](const auto& d) { return d.node == node->name; });
			}
			continue;
		}
		// Only the neural shader being compiled or assigned may carry a draft
		// interface; unrelated neural nodes keep strict validation.
		const int shaderUid = pass->shader->GetObjectID();
		if (!artifactShaders.contains(shaderUid) && !assignedNeuralShaders.contains(shaderUid)) continue;
		try
		{
			ValidatePassShader(node->data.Kind(), *pass->shader, render.Defaults());
		}
		catch (const std::invalid_argument& failure)
		{
			NEURUS_LOG("[GraphEditController] Neural shader manifest is not publishable: " << failure.what());
			continue;
		}
		// Connected obsolete sockets and newly declared unconnected inputs stay
		// as drafts while the manifest change or assignment is being wired; all
		// unrelated graph diagnostics remain blocking.
		std::erase_if(diagnostics, [&](const auto& d) {
			return d.node == node->name && IsNeuralDraftDiagnostic(d);
		});
	}
}

} // namespace

GraphEditController::GraphEditController(const ControllerContext& ctx)
{
	auto& events = ctx.events;
	events.Subscribe<editor::event::OperationScopeStarted>([this](const auto&) {
		Reset();
		m_grouped = true;
	});
	events.Subscribe<editor::event::OperationReplayStarted>([this](const auto&) { Reset(); });
	events.Subscribe<editor::event::OperationReplayFailed>([this](const auto&) { Reset(); });
	events.Subscribe<editor::event::OperationCommitRequested>([this, &ctx](const auto& e) {
		Flush(ctx);
		if (m_topologyChanged || !m_shaderUids.empty() || !m_neuralDraftShaders.empty() || m_publish)
			Commit(ctx, !e.grouped || e.historyReplay, m_publish);
	});
	events.Subscribe<editor::event::OperationCommitFinished>([this](const auto&) { Reset(); });
	events.Subscribe<editor::event::OperationRollbackStarted>([this](const auto&) { m_compensating = true; });
	events.Subscribe<editor::event::OperationRollbackFinished>([this, &ctx](const auto&) {
		const auto creations = std::move(m_creations);
		Reset();
		// The pool may assign a shared shader a lower UID than its dependent
		// definitions. Remove newly created graphs, then definitions, then the
		// remaining resources; DiscardCreation guards surviving references.
		for (int uid : creations)
			if (ctx.resources.Get<RenderGraphData>(uid))
				ctx.events.Emit(editor::event::GraphCreationDiscardRequested{uid});
		for (int uid : creations)
			if (ctx.resources.Get<RenderGraphNodeData>(uid))
				ctx.events.Emit(editor::event::GraphCreationDiscardRequested{uid});
		for (int uid : creations)
			if (ctx.resources.Get(uid))
				ctx.events.Emit(editor::event::GraphCreationDiscardRequested{uid});
	});
	events.Subscribe<editor::event::OperationHistoryCleared>([this](const auto&) { Reset(); });
	const auto keepTransitions = [this]() {
		// A wire may refer to a transient socket name. Keep its surrounding
		// stage transitions in place even though only the last one compiles.
		for (auto& [stage, draft] : m_pending) draft->mergeable = false;
	};
	events.Subscribe<editor::event::GraphDocumentChanged>([this, keepTransitions](const auto&) {
		keepTransitions();
		if (!m_compensating) m_topologyChanged = true;
	});
	events.Subscribe<editor::event::GraphAliasSetRequested>([keepTransitions](const auto&) { keepTransitions(); });
	events.Subscribe<editor::event::GraphResourceCreated>([this](const auto& e) {
		if (!m_compensating) m_creations.insert(e.uid);
	});
	events.Subscribe<editor::event::ShaderArtifactChanged>([this](const auto& e) {
		if (m_compensating) return;
		m_shaderUids.insert(e.uid);
		m_topologyChanged |= e.portsChanged;
	});
	events.Subscribe<editor::event::GraphShaderAssigned>([this, &ctx](const auto& e) {
		if (m_compensating || !e.shaderUid) return;
		const auto shader = ctx.resources.Get<ShaderData>(e.shaderUid);
		if (shader && shader->GetType() == ShaderType::NEURAL)
			m_neuralDraftShaders.insert(e.shaderUid);
	});
	events.Subscribe<editor::event::ShaderCompiled>([this, &ctx](const auto& e) {
		if (m_compensating || e.uploaded || !ctx.render || !ctx.render->ReferencesShader(e.shaderObjectId)) return;
		if (m_grouped) m_topologyChanged = true;
		else ctx.render->Publish();
	});
	events.Subscribe<editor::event::ShaderDraftQueued>([this](const auto& e) {
		if (m_compensating) return;
		auto& edit = *e.draft->transition;
		const Stage stage{edit.uid, edit.stage};
		auto& pending = m_pending[stage];
		// A structured edit has not generated its source yet. Explicit compile
		// must use that IR, not the code from before the edit.
		if (pending && pending->source == PassShaderEditSource::Structure)
			e.draft->source = PassShaderEditSource::Structure;
		if (pending && pending->mergeable)
		{
			auto& previous = *pending->transition;
			edit.before = std::move(previous.before);
			edit.portsChanged |= previous.portsChanged;
			previous.noOp = true;
		}
		pending = e.draft;
	});
	events.Subscribe<editor::event::ShaderSourceReplaced>([this](const auto& e) {
		m_pending.erase({e.shaderUid, e.stage});
	});
	events.Subscribe<editor::event::GraphFlushRequested>([this, &ctx](const auto& e) {
		try
		{
			Compile(ctx, {e.shaderUid, e.stage});
		}
		catch (const std::exception& failure)
		{
			ctx.events.Emit(editor::event::OperationRejected{failure.what()});
			if (!e.error) throw;
			*e.error = failure.what();
		}
	});
	events.Subscribe<editor::intent::PublishRenderGraph>([this, &ctx](const auto& e) {
		std::vector<CPUGraphDiagnostic> problems;
		Flush(ctx, &problems);
		const auto graph = Diagnostics(*ctx.render, true);
		problems.insert(problems.end(), graph.begin(), graph.end());
		if (e.diagnostics) *e.diagnostics = problems;
		if (!problems.empty()) return;
		if (m_grouped) m_publish = true;
		else Commit(ctx, false, true);
	});
}

void GraphEditController::Reset()
{
	m_pending.clear();
	m_shaderUids.clear();
	m_neuralDraftShaders.clear();
	m_creations.clear();
	m_topologyChanged = m_grouped = m_compensating = m_publish = false;
}

void GraphEditController::Compile(const ControllerContext& ctx, Stage stage, std::vector<CPUGraphDiagnostic>* diagnostics)
{
	const auto it = m_pending.find(stage);
	if (it == m_pending.end()) return;
	const auto& draft = *it->second;
	auto& edit = *draft.transition;
	const ShaderUnit* changed = nullptr;
	bool portsChanged = false;
	const auto problems = diagnostics ? diagnostics->size() : 0;
	try
	{
		ctx.events.Emit(editor::event::PassShaderDraftCompileRequested{
			edit.uid, edit.stage, draft.source, edit.before, changed, portsChanged, diagnostics});
	}
	catch (const std::exception& failure)
	{
		if (draft.origin.empty()) throw;
		throw std::invalid_argument(draft.origin + ": " + failure.what());
	}
	if (diagnostics && diagnostics->size() != problems)
	{
		if (!draft.origin.empty())
			for (auto i = problems; i < diagnostics->size(); ++i)
				(*diagnostics)[i].message = draft.origin + ": " + (*diagnostics)[i].message;
		return;
	}
	if (changed)
	{
		edit.after = *changed;
		edit.portsChanged |= portsChanged;
		m_shaderUids.insert(edit.uid);
		m_topologyChanged |= edit.portsChanged;
	}
	else edit.noOp = true;
	m_pending.erase(it);
}

void GraphEditController::Flush(const ControllerContext& ctx, std::vector<CPUGraphDiagnostic>* diagnostics)
{
	for (auto it = m_pending.begin(); it != m_pending.end(); )
		Compile(ctx, (it++)->first, diagnostics);
}

void GraphEditController::Commit(const ControllerContext& ctx, bool allowDrafts, bool requireCompiled)
{
	if (!ctx.render) return;
	auto& render = *ctx.render;
	render.InvalidateGraphView();
	auto diagnostics = Diagnostics(render, requireCompiled);
	if (!requireCompiled && !diagnostics.empty()
	    && (allowDrafts || !m_shaderUids.empty() || !m_neuralDraftShaders.empty()))
		AllowDraftDiagnostics(render, diagnostics, m_shaderUids, m_neuralDraftShaders, allowDrafts);
	if (!diagnostics.empty())
	{
		const auto& d = diagnostics.front();
		const auto location = d.port.empty() ? d.node : d.node + "." + d.port;
		throw std::invalid_argument(location + ": " + d.message);
	}

	for (int uid : m_shaderUids)
		if (const auto shader = ctx.resources.Get<ShaderData>(uid);
		    shader && shader->GetType() != ShaderType::NEURAL)
			shader->BumpVersion();
	// The graph snapshot names shader versions, even if no sockets changed.
	if (requireCompiled || m_topologyChanged || std::ranges::any_of(m_shaderUids,
		[&](int uid) { return render.ReferencesShader(uid); }))
		render.Publish();
	for (int uid : m_shaderUids)
		if (const auto shader = ctx.resources.Get<ShaderData>(uid); shader && shader->IsValid())
		{
			if (!render.ReferencesShader(uid)) render.UploadShader(*shader);
			ctx.events.Emit(editor::event::ShaderCompiled{uid, true});
		}
	if (m_topologyChanged || !m_shaderUids.empty()) notify::Mutated(ctx.events);
}

} // namespace neurus
