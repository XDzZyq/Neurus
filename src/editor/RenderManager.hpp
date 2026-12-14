/**
 * @file RenderManager.hpp
 * @brief Editor-owned render state: the graph document, its shaders and the config.
 *
 * The Editor tells the renderer what to draw through two values: `RenderConfig`
 * (copied into every frame snapshot) and `RenderGraphData` (published as a
 * compile request). Stored config and graph pointers stay null when the project
 * selects defaults. Effective reads use cached built-ins without adding them to
 * the project's resource pool or serialization.
 *
 * It is a state service, not a controller: it does not record operations, emit
 * events or mark the project dirty. Controllers and the Editor write through
 * `EditConfig()` and `SetGraph()`. The Editor owns the undo and
 * dirty policy around those writes.
 */

#pragma once

#include "asset/data/RenderGraphData.hpp"
#include "asset/ResourceRef.hpp"
#include "core/RenderConfig.hpp"

#include <memory>
#include <string>
#include <vector>

namespace neurus {

namespace project { struct ExportState; }

class BuiltInRenderData;
namespace render { class RenderRequestSink; }
class ResourceManager;
class ShaderData;
class RenderGraphNodeData;
struct CPUGraphDiagnostic;
struct RenderGraphView;

/**
 * @brief Owns optional project render data and publishes topology plus owned GPU uploads.
 *
 * Non-copyable, non-movable (borrows the pool and the request sink).
 */
class RenderManager
{
public:
	/**
	 * @brief Binds the service to the Editor's pool and request sink.
	 * @param resources  App-scoped pool; must outlive this service.
	 * @param sink       Renderer request sink, or null for a headless editor.
	 * @param renderDefaults Shared CPU defaults, or null to create a local provider.
	 */
	RenderManager(ResourceManager& resources, render::RenderRequestSink* sink,
	              std::shared_ptr<const BuiltInRenderData> renderDefaults);
	~RenderManager();

	RenderManager(const RenderManager&)            = delete;
	RenderManager& operator=(const RenderManager&) = delete;
	RenderManager(RenderManager&&)                 = delete;
	RenderManager& operator=(RenderManager&&)      = delete;

	/** @brief Selects default settings by clearing the stored config; the graph is untouched. */
	void ResetConfig();

	/**
	 * @brief Selects the cached built-in graph without storing it, preserving render settings.
	 *
	 * Publishes a null document; Renderer resolves it through its built-in provider.
	 * Missing legacy graph records remain absent on the next save.
	 */
	void ResetGraph(bool publish = true);

	/// @brief Materializes the effective default once as a project-owned resource.
	std::shared_ptr<RenderGraphData> CreateGraph(bool publish = true);
	const BuiltInRenderData& Defaults() const { return *m_renderDefaults; }
	std::vector<CPUGraphDiagnostic> Diagnostics() const;

	/**
	 * @brief Replaces the document and publishes it.
	 *
	 * Missing shader references select built-ins without populating the pool.
	 */
	bool SetGraph(std::unique_ptr<RenderGraphData> graph);

	const RenderConfig& Config() const { return m_config ? *m_config : DefaultRenderConfig(); }
	RenderConfig& EditConfig();
	std::shared_ptr<RenderConfig>& ConfigData() { return m_config; }
	const std::shared_ptr<RenderConfig>& ConfigData() const { return m_config; }

	/// @brief Effective read-only graph; reading a default never materializes project data.
	const RenderGraphData& Graph() const;
	RenderGraphView GraphView(std::uint64_t projectEpoch) const;
	void InvalidateGraphView();
	void InvalidateGraphLayout();
	void SetGraphEditError(std::string message);
	ResourceRef<RenderGraphData>& GraphData() { return m_graph; }
	const ResourceRef<RenderGraphData>& GraphData() const { return m_graph; }

	/**
	 * @brief Validates a graph clone, uploads its distinct custom shaders and posts a compile request.
	 *
	 * A document that fails CPU validation posts nothing and keeps the previous
	 * graph drawing; a built-in node whose shader fails @c ValidatePassShader falls back to
	 * the built-in shader. An invalid custom compute shader keeps the previous graph.
	 */
	void Publish();
	void UploadShader(const ShaderData& shader);

	/// Takes ownership of a pass shader created by an edit or restored from history.
	void RegisterShader(const std::shared_ptr<ShaderData>& shader);
	std::shared_ptr<RenderGraphNodeData> CreateNode(std::string name);
	void DiscardCreation(int uid);
	/// Borrowed editor-owned exports protect pooled resources from rejected-creation cleanup.
	void SetExportState(const project::ExportState* state) { m_exports = state; }

	/// @brief Whether an explicit graph node references this pooled shader.
	bool ReferencesShader(int uid) const;

	/// @brief Diagnostics for active graph selection and publication.
	std::vector<std::string>& Problems() { return m_problems; }
	const std::vector<std::string>& Problems() const { return m_problems; }

private:
	ResourceManager&   m_resources;
	const project::ExportState* m_exports = nullptr;
	render::RenderRequestSink* m_sink;
	std::shared_ptr<const BuiltInRenderData> m_renderDefaults;
	std::shared_ptr<RenderConfig> m_config;
	ResourceRef<RenderGraphData> m_graph;
	std::uint64_t m_graphRevision = 0;
	std::string m_graphEditError;
	bool m_graphLayoutOnly = false;
	std::vector<std::string> m_problems;
};

} // namespace neurus
