/**
 * @file GraphUploader.hpp
 * @brief Render-side service that maps the Editor's document onto pass instances.
 *
 * Retains the published CPU document together with its plain shader identities.
 * Each compile maps it onto a runtime graph and plans the resources declared by
 * its output tags.
 */

#pragma once

#include "render_api/RenderRequests.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace neurus {

class IPortSource;
class PassFactory;
class RenderCache;
class RenderGraph;
class RenderGraphData;

/**
 * @brief One upload or document problem, named by node and port.
 *
 * Render-owned copy of a document diagnostic, so the renderer never has to
 * include the data layer's validation type.
 */
struct GraphDiagnostic
{
	std::string node;
	std::string port;
	std::string message;

	bool operator==(const GraphDiagnostic&) const = default;
};

/**
 * @brief Outcome of one compile.
 *
 * @c graph is null when @c errors is not empty; the caller keeps the previous
 * graph drawing.
 */
struct GraphUploadResult
{
	std::unique_ptr<RenderGraph> graph;
	std::string color;  ///< Planned image key consumed by the overlay.
	bool depth = false;
	bool objectId = false;
	std::vector<GraphDiagnostic> errors;
};

/**
 * @brief Maps published documents onto the pass factory's instances.
 *
 * Non-copyable, non-movable.
 */
class GraphUploader
{
public:
	/**
	 * @brief Binds the service to the renderer's pass instances.
	 * @param factory       Runtime pass factory (borrowed).
	 * @param portCatalog   Built-in port contracts (borrowed).
	 * @param defaultGraph  Nonnull built-in topology used for null graph requests.
	 */
	GraphUploader(PassFactory& factory, const IPortSource& portCatalog,
	              std::shared_ptr<const RenderGraphData> defaultGraph);

	GraphUploader(const GraphUploader&)            = delete;
	GraphUploader& operator=(const GraphUploader&) = delete;
	GraphUploader(GraphUploader&&)                 = delete;
	GraphUploader& operator=(GraphUploader&&)      = delete;

	/**
	 * @brief Replaces the current topology with a published request.
	 *
	 * The request is copied in; the caller may drop its own reference. A null
	 * graph selects the cached built-in topology and has no shader selections.
	 */
	void SetPending(const render::CompileRenderGraphRequest& request);

	/// @brief Published topology hash carried by the last accepted request.
	std::uint64_t DocumentHash() const { return m_documentHash; }

	/**
	 * @brief Compiles the current document into a candidate runtime graph.
	 *
	 * Rejects a document that still carries a CPU shader reference, checks that
	 * every published shader selection matches its resident GPU resource, maps
	 * and compiles the runtime graph, and plans images from the document's tags.
	 * On failure the result carries diagnostics and no graph.
	 *
	 * @param cache  Resource cache whose plans follow the document.
	 */
	GraphUploadResult Compile(RenderCache& cache);

private:
	PassFactory& m_factory;
	const IPortSource& m_portCatalog;
	const std::shared_ptr<const RenderGraphData> m_defaultGraph;
	std::shared_ptr<const RenderGraphData> m_document;
	std::unordered_map<std::string, render::PublishedShader> m_shaders;
	std::unordered_map<std::string, render::PublishedNeuralShader> m_neuralShaders;
	std::uint64_t m_defaultHash = 0;
	std::uint64_t m_documentHash = 0;
};

} // namespace neurus
