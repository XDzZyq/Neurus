/**
 * @file ShadowTargets.hpp
 * @brief Shared per-light shadow target enumeration for the shadow passes.
 *
 * ShadowDepthPass and ShadowIntensityPass use these helpers both to declare
 * graph image accesses and to walk their recording loops, so the light filters
 * and target order cannot drift between planning and recording.
 */

#pragma once

#include "render_graph/GraphAccess.hpp"

#include <cstdint>
#include <vector>

namespace neurus {

class RenderCache;
struct LightSnapshot;
struct PassFrame;
struct RenderFrameSnapshot;

/// @brief One per-light target ShadowDepthPass records.
struct ShadowDepthTarget
{
	const LightSnapshot* light = nullptr;
	bool                 isSun = false;
	Image*               depthMap = nullptr;
	Image*               colorMap = nullptr;  ///< Null for sun lights.
};

/// @brief One per-light shadow map ShadowIntensityPass samples.
struct ShadowIntensityTarget
{
	const LightSnapshot* light = nullptr;
	bool                 isSun = false;
	Image*               shadowDepthMap = nullptr;
	uint32_t             layerIndex = 0;
};

/**
 * @brief Enumerates the lights ShadowDepthPass records, in record order.
 *
 * Cubemap targets (point/spot/area) come first, then sun targets. Respects the
 * frame's scene/camera availability and the pass's per-loop filters.
 */
std::vector<ShadowDepthTarget> CollectShadowDepthTargets(const PassFrame& frame);

/**
 * @brief Enumerates the lights ShadowIntensityPass samples, in record order.
 *
 * Cubemap targets (point/spot/area) come first, then sun targets. Respects the
 * frame's scene/camera availability, provided pass ports and per-loop filters.
 */
std::vector<ShadowIntensityTarget> CollectShadowIntensityTargets(const PassFrame& frame);

/**
 * @brief Appends ShadowDepthPass's per-light shadow map writes to graph accesses.
 */
void AppendShadowDepthAccesses(const PassFrame& frame,
                               std::vector<GraphImageAccess>& images);

/**
 * @brief Appends ShadowIntensityPass's per-light shadow map reads to graph accesses.
 */
void AppendShadowIntensityAccesses(const PassFrame& frame,
                                   std::vector<GraphImageAccess>& images);

} // namespace neurus
