#pragma once

#include <map>
#include <memory>
#include <set>
#include <utility>
#include <vector>

namespace neurus {

struct ControllerContext;
struct CPUGraphDiagnostic;
struct ShaderDraft;
enum class ShaderType;

/// Collects domain facts until the operation system accepts or compensates the edit.
class GraphEditController
{
public:
	explicit GraphEditController(const ControllerContext& ctx);

private:
	using Stage = std::pair<int, ShaderType>;
	void Reset();
	void Compile(const ControllerContext& ctx, Stage stage, std::vector<CPUGraphDiagnostic>* diagnostics = nullptr);
	void Flush(const ControllerContext& ctx, std::vector<CPUGraphDiagnostic>* diagnostics = nullptr);
	void Commit(const ControllerContext& ctx, bool allowDrafts, bool requireCompiled);

	std::map<Stage, std::shared_ptr<ShaderDraft>> m_pending;
	std::set<int> m_shaderUids, m_neuralDraftShaders, m_creations;
	bool m_topologyChanged = false;
	bool m_grouped = false;
	bool m_compensating = false;
	bool m_publish = false;
};

} // namespace neurus
