#include "editor/GraphEditCoordinator.hpp"

#include "asset/data/render_graph/CPUGraphValidation.hpp"
#include "editor/ShaderDraft.hpp"
#include "editor/events/EventBus.hpp"
#include "editor/events/GraphEvents.hpp"
#include "editor/events/OperationEvents.hpp"

#include <map>

namespace neurus {

GraphEditCoordinator::GraphEditCoordinator(EventQueue& events) : m_events(events)
{
	events.Subscribe<editor::event::OperationScopeStarted>([this](const auto&) {
		Reset();
		m_grouped = true;
	});
	events.Subscribe<editor::event::OperationReplayStarted>([this](const auto&) { Reset(); });
	events.Subscribe<editor::event::OperationReplayFailed>([this](const auto&) { Reset(); });
	events.Subscribe<editor::event::OperationCommitRequested>([this](const auto& e) {
		Commit(!e.grouped || e.historyReplay);
	});
	events.Subscribe<editor::event::OperationCommitFinished>([this](const auto&) { Reset(); });
	events.Subscribe<editor::event::OperationRollbackStarted>([this](const auto&) { m_compensating = true; });
	events.Subscribe<editor::event::OperationRollbackFinished>([this](const auto&) {
		for (const int uid : m_creations)
			m_events.Emit(editor::event::GraphCreationDiscardRequested{uid});
		Reset();
	});
	events.Subscribe<editor::event::OperationHistoryCleared>([this](const auto&) { Reset(); });
	events.Subscribe<editor::event::GraphDocumentChanged>([this](const auto&) {
		if (!m_compensating) m_topologyChanged = true;
	});
	events.Subscribe<editor::event::GraphResourceCreated>([this](const auto& e) {
		if (!m_compensating) m_creations.insert(e.uid);
	});
	events.Subscribe<editor::event::ShaderArtifactChanged>([this](const auto& e) {
		if (m_compensating) return;
		m_shaderUids.insert(e.uid);
		m_topologyChanged |= e.portsChanged;
	});
	events.Subscribe<editor::event::ShaderDraftQueued>([this](const auto& e) {
		if (!m_compensating) m_drafts.push_back(e.draft);
	});
}

void GraphEditCoordinator::Reset()
{
	m_drafts.clear();
	m_shaderUids.clear();
	m_creations.clear();
	m_topologyChanged = m_grouped = m_compensating = m_publish = false;
}

void GraphEditCoordinator::FlushDrafts(std::vector<CPUGraphDiagnostic>* diagnostics)
{
	std::map<std::pair<int, ShaderType>, std::vector<std::shared_ptr<ShaderDraft>>> stages;
	for (const auto& draft : m_drafts)
		if (draft->source && !draft->noOp) stages[{draft->uid, draft->stage}].push_back(draft);
	for (auto& [key, drafts] : stages)
	{
		auto& first = *drafts.front();
		const ShaderUnit* changed = nullptr;
		bool portsChanged = false;
		const auto problems = diagnostics ? diagnostics->size() : 0;
		m_events.Emit(editor::event::PassShaderDraftCompileRequested{
			key.first, key.second, *drafts.back()->source, first.before, changed, portsChanged, diagnostics});
		if (diagnostics && diagnostics->size() != problems) continue;
		for (const auto& draft : drafts)
			if (draft.get() != &first || !changed) draft->noOp = true;
		if (changed)
		{
			first.after = *changed;
			first.source.reset();
			first.portsChanged = portsChanged;
			m_shaderUids.insert(key.first);
			m_topologyChanged |= portsChanged;
		}
	}
}

void GraphEditCoordinator::Commit(bool allowDrafts)
{
	FlushDrafts();
	if (m_topologyChanged || !m_shaderUids.empty() || m_publish)
		m_events.Emit(editor::event::GraphCommitRequested{
			m_topologyChanged, m_shaderUids, allowDrafts, m_publish});
}

void GraphEditCoordinator::RequestPublication()
{
	if (m_grouped)
		m_publish = true;
	else
		m_events.Emit(editor::event::GraphCommitRequested{false, {}, false, true});
}

} // namespace neurus
