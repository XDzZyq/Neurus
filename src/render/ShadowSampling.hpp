#pragma once

#include "render_api/RenderFrameSnapshot.hpp"

namespace neurus
{

// Both shadow passes must use this exact origin for the current rectangle sample.
inline glm::vec3 AreaShadowSamplePosition(const LightSnapshot& light, const glm::vec2& sample)
{
	return light.position + light.areaRight * sample.x + light.areaUp * sample.y;
}

} // namespace neurus
