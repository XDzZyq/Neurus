#include "editor/viewport/SceneGizmoGeometry.hpp"

#include "render_api/overlay/GizmoDrawList.hpp"
#include "scene/Scene.hpp"

#include <algorithm>
#include <array>
#include <cmath>

namespace neurus
{
namespace
{

constexpr int CIRCLE_SEGMENTS = 48;
constexpr float TWO_PI = 6.283185307179586f;
// Sun, spot and camera outlines are compact symbols, not shadow/clip ranges.
constexpr float SYMBOL_LENGTH = 1.0f;
constexpr float SUN_RADIUS = 0.15f;
constexpr float POINT_MARKER_RADIUS = 0.15f;

bool finite(const glm::vec3& value)
{
	return std::isfinite(value.x) && std::isfinite(value.y) && std::isfinite(value.z);
}

void appendLine(GizmoDrawList& out, const glm::vec3& a, const glm::vec3& b, uint32_t rgba)
{
	if (!finite(a) || !finite(b)) return;
	OverlaySegment segment{};
	segment.a = a;
	segment.b = b;
	segment.width = 2.0f;
	segment.rgba = rgba;
	segment.flags = OverlayFlag::Smooth;
	out.segments.push_back(segment);
}

void basis(const glm::vec3& normal, glm::vec3& u, glm::vec3& v)
{
	const glm::vec3 seed = std::abs(normal.z) < 0.9f ? glm::vec3(0, 0, 1) : glm::vec3(1, 0, 0);
	u = glm::normalize(glm::cross(seed, normal));
	v = glm::cross(normal, u);
}

void appendCircle(GizmoDrawList& out, const glm::vec3& center,
                  const glm::vec3& u, const glm::vec3& v, float radius, uint32_t rgba)
{
	if (!std::isfinite(radius) || radius <= 0.0f) return;
	glm::vec3 previous = center + u * radius;
	for (int i = 1; i <= CIRCLE_SEGMENTS; ++i)
	{
		const float angle = TWO_PI * static_cast<float>(i) / CIRCLE_SEGMENTS;
		const glm::vec3 next = center + radius * (u * std::cos(angle) + v * std::sin(angle));
		appendLine(out, previous, next, rgba);
		previous = next;
	}
}

void appendLight(const Light& light, const Camera& viewCamera, GizmoDrawList& out, uint32_t rgba)
{
	const glm::vec3 center = light.GetPosition();
	const glm::vec3 direction = light.GetDirection();
	glm::vec3 u, v;
	basis(direction, u, v);
	switch (light.light_type)
	{
	case POINTLIGHT:
	{
		// A view-facing circle shows the spherical emitter's physical radius.
		const glm::mat4 inverseView = glm::inverse(viewCamera.GetViewMatrix());
		appendCircle(out, center, glm::vec3(inverseView[0]), glm::vec3(inverseView[1]), light.light_radius, rgba);
		// The marker stays visible even when the physical emitter radius is zero.
		appendCircle(out, center, glm::vec3(inverseView[0]), glm::vec3(inverseView[1]), POINT_MARKER_RADIUS, rgba);
		break;
	}
	case SUNLIGHT:
		appendCircle(out, center, u, v, SUN_RADIUS, rgba);
		appendLine(out, center, center + direction * SYMBOL_LENGTH, rgba);
		break;
	case AREALIGHT:
	{
		// Match the half-axes and emitting side used by the LTC light snapshot.
		const glm::mat4 model = light.GetModelMatrix();
		const glm::vec3 right = glm::vec3(model[0]) * light.area_ratio;
		const glm::vec3 up = -glm::vec3(model[2]);
		const std::array<glm::vec3, 4> corners = {
			center - right - up, center + right - up,
			center + right + up, center - right + up,
		};
		for (size_t i = 0; i < corners.size(); ++i)
			appendLine(out, corners[i], corners[(i + 1) % corners.size()], rgba);
		const glm::vec3 normal = glm::cross(right, up);
		if (glm::dot(normal, normal) >= 1e-12f)
			appendLine(out, center, center + glm::normalize(normal) * SYMBOL_LENGTH, rgba);
		break;
	}
	case SPOTLIGHT:
	{
		if (!std::isfinite(light.spot_outer_cutoff)) break;
		// Bound the displayed half-angle below 90 degrees so malformed data cannot
		// turn one icon into an unbounded cone.
		const float cosine = std::clamp(light.spot_outer_cutoff, 0.01f, 1.0f);
		const float radius = SYMBOL_LENGTH * std::sqrt(1.0f - cosine * cosine) / cosine;
		const glm::vec3 base = center + direction * SYMBOL_LENGTH;
		appendCircle(out, base, u, v, radius, rgba);
		for (const glm::vec3& edge : {u, -u, v, -v})
			appendLine(out, center, base + edge * radius, rgba);
		break;
	}
	default:
		break;
	}
}

void appendCamera(const Camera& camera, GizmoDrawList& out, uint32_t rgba)
{
	if (!std::isfinite(camera.cam_pers) || camera.cam_pers <= 0.0f || camera.cam_pers >= 180.0f
	    || !std::isfinite(camera.cam_w) || !std::isfinite(camera.cam_h)
	    || camera.cam_w <= 0.0f || camera.cam_h <= 0.0f)
		return;

	// Camera viewing is target-driven. Its cached view, not the object's Euler
	// transform, is authoritative; the camera view uses -Z forward.
	const glm::mat4 inverseView = glm::inverse(camera.GetViewMatrix());
	const glm::vec3 eye = camera.GetPosition();
	const glm::vec3 right(inverseView[0]);
	const glm::vec3 up(inverseView[1]);
	const glm::vec3 center = eye - glm::vec3(inverseView[2]) * SYMBOL_LENGTH;
	const float halfHeight = std::tan(glm::radians(camera.cam_pers) * 0.5f) * SYMBOL_LENGTH;
	const float halfWidth = halfHeight * camera.cam_w / camera.cam_h;
	const std::array<glm::vec3, 4> corners = {
		center - right * halfWidth - up * halfHeight,
		center + right * halfWidth - up * halfHeight,
		center + right * halfWidth + up * halfHeight,
		center - right * halfWidth + up * halfHeight,
	};
	for (size_t i = 0; i < corners.size(); ++i)
	{
		appendLine(out, eye, corners[i], rgba);
		appendLine(out, corners[i], corners[(i + 1) % corners.size()], rgba);
	}
	// A small roof marks the camera's up side without filling the frame.
	const glm::vec3 top = center + up * halfHeight;
	appendLine(out, top - right * halfWidth * 0.3f, top + up * halfHeight * 0.4f, rgba);
	appendLine(out, top + up * halfHeight * 0.4f, top + right * halfWidth * 0.3f, rgba);
}

} // namespace

void AppendSceneGizmos(const Scene& scene, const Camera& viewCamera, GizmoDrawList& out)
{
	// Match kHighlightColour in overlay_copy.comp.glsl; gizmo lines stay opaque.
	const uint32_t selectedColor = PackOverlayColor(glm::vec4(1.0f, 0.55f, 0.0f, 1.0f));
	for (const auto& [uid, light] : scene.light_list)
	{
		if (light && light->is_viewport)
			appendLight(*light, viewCamera, out, scene.selections.IsSelected(light.get()) ? selectedColor : 0xFF000000u);
	}
	for (const auto& [uid, camera] : scene.cam_list)
	{
		if (camera && camera->is_viewport && camera->GetObjectID() != viewCamera.GetObjectID())
			appendCamera(*camera, out, scene.selections.IsSelected(camera.get()) ? selectedColor : 0xFF000000u);
	}
}

} // namespace neurus
