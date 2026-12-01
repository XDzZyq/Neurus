#pragma once

namespace neurus
{

class Scene;
class Camera;
struct GizmoDrawList;

/** @brief Append visible light and camera wireframes before the transform handles. */
void AppendSceneGizmos(const Scene& scene, const Camera& viewCamera, GizmoDrawList& out);

} // namespace neurus
