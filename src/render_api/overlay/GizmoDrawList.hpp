/**
 * @file GizmoDrawList.hpp
 * @brief Vulkan-free payload for scene wireframes and transform gizmo guides.
 *
 * Holds derived light/camera outlines and transient transform interaction feedback,
 * rebuilt on scene edits, selection changes and camera changes.
 * Deliberately smaller than DebugDrawList: no revision counter (the payload is
 * a handful of primitives and is written unconditionally), no x-ray split
 * (every guide must be visible through geometry), and no wire meshes.
 *
 * Draw order matters: with depth testing off and alpha-over blending, whatever
 * is submitted last lands on top, so segments are drawn before points and the
 * pivot dot sits above the axis line rather than under it.
 */

#pragma once

#include "render_api/overlay/OverlayGeometry.hpp"

#include <vector>

namespace neurus
{

/**
 * @brief Everything the gizmo pass draws this frame.
 *
 * Published unconditionally: a frame without visible scene shapes or transform
 * handles carries a cleared list, and the pass early-outs on Empty().
 */
struct GizmoDrawList
{
	/// @brief Scene wireframes, constraint axes and rotation arcs, in world space.
	std::vector<OverlaySegment> segments;

	/// @brief Pivot marker and any handle dots, in world space.
	std::vector<OverlayPointSprite> points;

	/// @brief True when nothing needs drawing (lets the pass skip entirely).
	bool Empty() const { return segments.empty() && points.empty(); }

	/// @brief Drops all geometry but keeps the allocated capacity for the next rebuild.
	void Clear()
	{
		segments.clear();
		points.clear();
	}
};

} // namespace neurus
