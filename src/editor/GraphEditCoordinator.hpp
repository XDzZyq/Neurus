#pragma once

#include <memory>
#include <set>
#include <vector>

namespace neurus {

class EventQueue;
struct CPUGraphDiagnostic;
struct ShaderDraft;

/// Editor-owned domain transaction state, collected from mutation facts rather
/// than history records. Compilation and publication follow operation boundaries.
class GraphEditCoordinator
{
public:
	explicit GraphEditCoordinator(EventQueue& events);
	void FlushDrafts(std::vector<CPUGraphDiagnostic>* diagnostics = nullptr);
	void RequestPublication();

private:
	void Commit(bool allowDrafts);
	void Reset();
	EventQueue& m_events;
	std::vector<std::shared_ptr<ShaderDraft>> m_drafts;
	std::set<int> m_shaderUids, m_creations;
	bool m_topologyChanged = false;
	bool m_grouped = false;
	bool m_compensating = false;
	bool m_publish = false;
};

} // namespace neurus
