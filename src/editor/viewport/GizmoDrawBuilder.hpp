/**
 * @file GizmoDrawBuilder.hpp
 * @brief Builds light/camera wireframes and the armed or resting transform handle.
 *
 * Owned by value by the Editor; it subscribes to nothing and mutates nothing, so
 * only a Rebuild() the owner asks for can change the picture.
 *
 * The resting translate handle and the armed gesture's guide share one geometry
 * path: resting is exactly "Move mode, no axis chosen yet", so it reuses the
 * unconstrained branch and differs only in brightness. Both anchor on the
 * object's **live** position, while the **rotation** comes from the gesture's
 * frozen Before() snapshot: guides that spun with the object would destroy the
 * reference a rotation is measured against.
 *
 * Guide length, arc radius and arrowhead size are fixed pixel budgets, so a
 * camera change marks the list dirty even though the gesture did not move.
 * Scene wireframes remain visible with nothing selected or armed. A frame with
 * no visible shapes or handle produces a cleared list rather than no list.
 */

#pragma once

#include "render_api/overlay/GizmoDrawList.hpp"

namespace neurus
{

class EditorViewport;
class Scene;
class TransformGizmo;
struct TransformSnapshot;

/**
 * @brief Flattens scene wireframes and transform handles into segments and sprites.
 *
 * Non-copyable: the renderer holds a pointer to the list this object owns.
 */
class GizmoDrawBuilder
{
public:
	GizmoDrawBuilder() = default;
	GizmoDrawBuilder(const GizmoDrawBuilder&) = delete;
	GizmoDrawBuilder& operator=(const GizmoDrawBuilder&) = delete;

	/// @brief Request a rebuild on the next Rebuild() call.
	void MarkDirty() { m_dirty = true; }

	/**
	 * @brief Regenerate the list from @p gizmo, sized against @p vp. No-op when clean.
	 *
	 * @param live The anchor object's current transform - the gesture's target while
	 *             one is armed, the selection's active object otherwise - or nullptr
	 *             when there is none. A gesture whose target was deleted mid-drag
	 *             passes nullptr and falls back to the frozen Before() snapshot.
	 * @param scene Optional scene whose visible light/camera shapes precede the handle.
	 *
	 * An invalid viewport clears the list. A pivot behind the eye or no live handle
	 * omits only the transform guides, preserving any visible scene wireframes.
	 */
	void Rebuild(const TransformGizmo& gizmo, const EditorViewport& vp,
	             const TransformSnapshot* live, const Scene* scene = nullptr);

	/// @brief This frame's guides.
	const GizmoDrawList& List() const { return m_list; }

	bool IsDirty() const { return m_dirty; }

private:
	GizmoDrawList m_list;

	/// @brief Starts dirty so the first Edit() populates the list.
	bool m_dirty = true;
};

} // namespace neurus
