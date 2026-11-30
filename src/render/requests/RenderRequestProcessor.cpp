#include "RenderRequestProcessor.hpp"

#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace neurus {

RenderRequestProcessor::RenderRequestProcessor(std::function<void()> drainFrames,
                                               RenderCache& cache,
                                               GeometryPass* geometryPass,
                                               std::function<void()> restartAccumulation,
                                               std::function<void()> markOverlaysDirty,
                                               std::function<void(const render::CompileRenderGraphRequest&)> setPendingGraph,
                                                  std::function<GeometryPass*()> geometryProvider)
	: m_executor(std::move(drainFrames), cache, /*uploader=*/nullptr, geometryPass, std::move(geometryProvider))
	, m_restartAccumulation(std::move(restartAccumulation))
	, m_markOverlaysDirty(std::move(markOverlaysDirty))
	, m_setPendingGraph(std::move(setPendingGraph))
{
}

void RenderRequestProcessor::Post(render::RenderRequest&& request)
{
	m_queue.Push(std::move(request));
}

void RenderRequestProcessor::Drain()
{
	// Whole batch at once: a request a handler posts lands in the next TakeAll(),
	// never mid-iteration over this one.
	std::vector<render::RenderRequest> batch = m_queue.TakeAll();
	for (const render::RenderRequest& request : batch)
	{
		std::visit(
			[this](const auto& typed)
			{
				using T = std::decay_t<decltype(typed)>;

				// Overlays only: keep the converged scene image and redraw on top
				// of it. This is the one request that must NOT restart
				// accumulation - that would throw away the image the redraw
				// exists for.
				if constexpr (std::is_same_v<T, render::RedrawOverlaysRequest>)
				{
					if (m_markOverlaysDirty) m_markOverlaysDirty();
				}
				else
				{
					// Every other request changes scene content, GPU resources or
					// the view, which invalidates the accumulated average. The
					// restart happens before the handler runs, as it always has.
					if (m_restartAccumulation) m_restartAccumulation();

					// A graph document replaces the topology. The renderer keeps
					// the previous graph when compilation fails; the request still
					// counts as a restart.
					if constexpr (std::is_same_v<T, render::CompileRenderGraphRequest>)
					{
						if (m_setPendingGraph) m_setPendingGraph(typed);
					}
					// render::ResetAccumulationRequest exists to ask for exactly the restart
					// above, so it stops here instead of reaching the executor.
					else if constexpr (!std::is_same_v<T, render::ResetAccumulationRequest>)
					{
						m_executor.Execute(typed);
					}
				}
			},
			request);
	}
}

void RenderRequestProcessor::SetUploadManager(UploadManager* uploader)
{
	m_executor.SetUploadManager(uploader);
}

} // namespace neurus
