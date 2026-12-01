/**
 * @file test_gizmo_draw_builder.cpp
 * @brief CPU verification of GizmoDrawBuilder: what the guide looks like, and when.
 *
 * The builder's output is a vertex buffer. On screen a wrong list still draws
 * *something* plausible — lines at a pivot, in axis colours — so five contracts
 * nothing downstream can check:
 *
 *   1. The list is derived, never authored. One Rebuild() per dirty flag, and a
 *      clean builder ignores every change made since. Everything that changes the
 *      picture has to go through MarkDirty(), which is why the gate is pinned first:
 *      a stale list is indistinguishable from a correct one in a screenshot.
 *   2. The primitive counts *are* the mode. Move ends in arrowheads, Scale in boxes,
 *      Rotate in neither plus a ring, and a free Rotate in four rings. A mode that
 *      quietly drew another mode's decoration looks right in a screenshot of the
 *      other mode.
 *   3. The pivot rides the object; the rotation does not. Only a Rotate can tell the
 *      two sources apart, and only if the guide's own direction is checked against
 *      the frozen snapshot — guides that spun with the object would destroy the
 *      reference the rotation is measured against.
 *   4. Every size is a fixed pixel budget over PixelsPerWorldUnit(), so the world
 *      length must scale with depth. That is the whole reason a camera dolly is a
 *      rebuild.
 *   5. Dimming is RGB, never alpha. A translucent guide washes out over bright
 *      geometry, so every primitive is fully opaque in every state.
 *
 * No GPU: a bare Camera, an EditorViewport and a Transform3D, exactly as the Editor
 * pushes them in.
 */

#include <gtest/gtest.h>

#include "editor/viewport/GizmoDrawBuilder.hpp"
#include "editor/viewport/EditorViewport.hpp"
#include "editor/viewport/TransformGizmo.hpp"
#include "scene/Camera.hpp"
#include "scene/Transform.hpp"
#include "scene/Scene.hpp"
#include "asset/ResourceManager.hpp"
#include "editor/Editor.hpp"
#include "render_api/RenderRequests.hpp"

#include <glm/glm.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>

using namespace neurus;

namespace {

constexpr uint32_t kW = 800u;
constexpr uint32_t kH = 600u;
constexpr int      kUid = 7;

/// @brief Chords in one Rotate ring. Mirrors GizmoDrawBuilder.cpp's kArcChords: the
/// count is the only handle a test has on "this is a ring and not a line".
constexpr size_t kChords = 48u;

/// @brief Segments in one Move guide: the line plus two arrowheads of four barbs.
constexpr size_t kMoveGuideSegments = 9u;

float SegLength(const OverlaySegment& s)
{
	return glm::length(s.b - s.a);
}

/**
 * @brief The guide's axis line.
 *
 * Found by length rather than by index: the line spans 144 logical pixels while an
 * arrowhead barb is ~17 and an arc chord ~7, so the longest segment is the line by a
 * wide margin — and the answer does not depend on the order things were pushed in.
 */
const OverlaySegment& AxisLine(const GizmoDrawList& list)
{
	return *std::max_element(list.segments.begin(), list.segments.end(),
	                         [](const OverlaySegment& a, const OverlaySegment& b) {
		                         return SegLength(a) < SegLength(b);
	                         });
}

size_t CountSegments(const GizmoDrawList& list, uint32_t rgba)
{
	return static_cast<size_t>(std::count_if(
	    list.segments.begin(), list.segments.end(),
	    [rgba](const OverlaySegment& s) { return s.rgba == rgba; }));
}

size_t CountPoints(const GizmoDrawList& list, uint32_t shape)
{
	return static_cast<size_t>(std::count_if(
	    list.points.begin(), list.points.end(),
	    [shape](const OverlayPointSprite& p) { return p.shape == shape; }));
}

/// @brief Farthest chord endpoint from @p pivot among the segments @p pick accepts.
template <typename Pick>
float RingRadius(const GizmoDrawList& list, const glm::vec3& pivot, Pick pick)
{
	float r = 0.0f;
	for (const OverlaySegment& s : list.segments)
	{
		if (pick(s))
			r = std::max(r, glm::length(s.a - pivot));
	}
	return r;
}

/// @brief Contract 5: nothing the gizmo draws is ever translucent.
bool AllOpaque(const GizmoDrawList& list)
{
	for (const OverlaySegment& s : list.segments)
	{
		if (((s.rgba >> 24) & 0xFFu) != 0xFFu)
			return false;
	}
	for (const OverlayPointSprite& p : list.points)
	{
		if (((p.rgba >> 24) & 0xFFu) != 0xFFu)
			return false;
	}
	return true;
}

/// @brief The colour a free Rotate's view ring is drawn in: plain white, full alpha.
const uint32_t kWhite = PackOverlayColor(glm::vec4(1.0f));

} // namespace

/**
 * @brief The project's camera convention: eye at (0,-5,0), target the origin, Z up.
 *
 * Same pose as test_editor_viewport.cpp, for the same reason — world +Y is exactly
 * the view axis, so "the ring a free Rotate turns about" is a nameable direction.
 */
class GizmoDrawBuilderTest : public ::testing::Test
{
protected:
	void SetUp() override
	{
		m_cam.ChangeCamRatio(static_cast<float>(kW), static_cast<float>(kH));
		m_cam.SetPosition(glm::vec3(0.0f, -5.0f, 0.0f));
		m_cam.SetTarPos(glm::vec3(0.0f));

		m_vp.SetViewportSize(glm::uvec2(kW, kH), glm::uvec2(kW, kH));
		m_vp.SetCamera(&m_cam);
	}

	/// @brief A live anchor at @p position: no rotation, unit scale.
	static TransformSnapshot Anchor(const glm::vec3& position = glm::vec3(0.0f))
	{
		TransformSnapshot snap{};
		snap.position = position;
		return snap;
	}

	/// @brief The pivot dot, which Rebuild() pushes last of everything.
	const OverlayPointSprite& Pivot() const { return m_builder.List().points.back(); }

	Camera           m_cam;
	EditorViewport   m_vp;
	TransformGizmo   m_gizmo;
	GizmoDrawBuilder m_builder;
	Transform3D      m_target;
};

TEST_F(GizmoDrawBuilderTest, PointLightRadiusAndFixedMarker_AreBlackViewFacingCirclesWithoutSelection)
{
	ResourceManager resources;
	Scene scene;
	auto light = resources.Load<Light>(POINTLIGHT);
	light->SetPosition(glm::vec3(1.0f, 2.0f, 3.0f));
	light->SetRadius(0.75f);
	scene.UseLight(light);

	m_vp.RebuildOverlays(scene);
	const auto& list = m_vp.GizmoList();
	ASSERT_EQ(list.segments.size(), 2 * kChords);
	EXPECT_TRUE(list.points.empty());
	EXPECT_TRUE(m_vp.DebugList().segments.empty());
	for (size_t i = 0; i < list.segments.size(); ++i)
	{
		const auto& segment = list.segments[i];
		EXPECT_EQ(segment.rgba, 0xFF000000u);
		EXPECT_NEAR(glm::length(segment.a - light->GetPosition()), i < kChords ? 0.75f : 0.15f, 1e-5f);
		EXPECT_NEAR(glm::dot(segment.a - light->GetPosition(), m_vp.ViewAxis()), 0.0f, 1e-5f);
	}
	EXPECT_LT(glm::length(list.segments[kChords - 1].b - list.segments.front().a), 1e-5f);
	EXPECT_LT(glm::length(list.segments.back().b - list.segments[kChords].a), 1e-5f);

	RenderFrameSnapshot snapshot;
	Editor::BuildSnapshot(&scene, RenderConfig{}, &m_cam, nullptr, &list, snapshot);
	EXPECT_FALSE(snapshot.hasDebugDraw);
	EXPECT_EQ(snapshot.gizmoDraw.segments.size(), 2 * kChords);
	light->SetRadius(0.01f);
	m_vp.MarkOverlaysDirty();
	m_vp.RebuildOverlays(scene);
	EXPECT_NEAR(glm::length(m_vp.GizmoList().segments.front().a - light->GetPosition()), 0.01f, 1e-5f);
	EXPECT_NEAR(glm::length(m_vp.GizmoList().segments[kChords].a - light->GetPosition()), 0.15f, 1e-5f);
	// Published geometry is owned; subsequent editor changes cannot resize it.
	EXPECT_NEAR(glm::length(snapshot.gizmoDraw.segments.front().a - light->GetPosition()), 0.75f, 1e-5f);
	light->SetRadius(0.0f);
	m_vp.MarkOverlaysDirty();
	m_vp.RebuildOverlays(scene);
	ASSERT_EQ(m_vp.GizmoList().segments.size(), kChords);
	EXPECT_NEAR(glm::length(m_vp.GizmoList().segments.front().a - light->GetPosition()), 0.15f, 1e-5f);
}

TEST_F(GizmoDrawBuilderTest, SunDirectionAndSpotCone_FollowLightRotationAndCutoff)
{
	ResourceManager resources;
	Scene scene;
	auto sun = resources.Load<Light>(SUNLIGHT);
	sun->SetPosition(glm::vec3(2.0f, 1.0f, 0.0f));
	sun->SetRotation(glm::vec3(35.0f, 0.0f, 70.0f));
	scene.UseLight(sun);
	m_vp.RebuildOverlays(scene);
	const auto& sunLines = m_vp.GizmoList().segments;
	ASSERT_EQ(sunLines.size(), kChords + 1);
	EXPECT_LT(glm::length(sunLines.back().a - sun->GetPosition()), 1e-5f);
	EXPECT_LT(glm::length(sunLines.back().b - sun->GetPosition() - sun->GetDirection()), 1e-5f);
	for (size_t i = 0; i < kChords; ++i)
		EXPECT_NEAR(glm::dot(sunLines[i].a - sun->GetPosition(), sun->GetDirection()), 0.0f, 1e-5f);

	scene.ClearObjects();
	auto spot = resources.Load<Light>(SPOTLIGHT);
	spot->SetRotation(glm::vec3(-35.0f, 0.0f, 50.0f));
	spot->SetOuterCutoff(0.8f);
	scene.UseLight(spot);
	m_vp.MarkOverlaysDirty();
	m_vp.RebuildOverlays(scene);
	const auto& cone = m_vp.GizmoList().segments;
	ASSERT_EQ(cone.size(), kChords + 4);
	for (size_t i = kChords; i < cone.size(); ++i)
	{
		EXPECT_LT(glm::length(cone[i].a - spot->GetPosition()), 1e-5f);
		EXPECT_NEAR(glm::dot(glm::normalize(cone[i].b - cone[i].a), spot->GetDirection()), 0.8f, 1e-5f);
	}
}

TEST_F(GizmoDrawBuilderTest, AreaLightRectangleAndDirection_MatchLightingPlaneAndSelection)
{
	ResourceManager resources;
	Scene scene;
	auto light = resources.Load<Light>(AREALIGHT);
	light->SetPosition(glm::vec3(2.0f, -1.0f, 3.0f));
	light->SetRotation(glm::vec3(-35.0f, 20.0f, 50.0f));
	scene.UseLight(light);
	for (const float sign : {1.0f, -1.0f})
	{
		light->SetScale(glm::vec3(sign * 2.0f, 3.0f, 0.5f));
		for (const float ratio : {0.5f, 2.0f})
		{
			light->SetRatio(ratio);
			const auto emitter = render::MakeLightSnapshot(*light);
			const glm::vec3 normal = glm::normalize(glm::cross(emitter.areaRight, emitter.areaUp));
			m_vp.MarkOverlaysDirty();
			m_vp.RebuildOverlays(scene);
			const auto& lines = m_vp.GizmoList().segments;
			ASSERT_EQ(lines.size(), 5u);
			EXPECT_TRUE(m_vp.DebugList().segments.empty());
			size_t edges = 0, directions = 0;
			for (const auto& line : lines)
			{
				EXPECT_EQ(line.rgba, 0xFF000000u);
				EXPECT_FLOAT_EQ(line.width, 2.0f);
				if (glm::length(line.a - emitter.position) < 1e-5f)
				{
					++directions;
					EXPECT_LT(glm::length(line.b - emitter.position - normal), 1e-5f);
					continue;
				}
				++edges;
				for (const auto& point : {line.a, line.b})
				{
					const glm::vec3 offset = point - emitter.position;
					EXPECT_NEAR(glm::dot(offset, normal), 0.0f, 1e-5f);
					EXPECT_NEAR(std::abs(glm::dot(offset, glm::normalize(emitter.areaRight))), 2.0f * ratio, 1e-5f);
					EXPECT_NEAR(std::abs(glm::dot(offset, glm::normalize(emitter.areaUp))), 0.5f, 1e-5f);
				}
				EXPECT_TRUE(std::abs(SegLength(line) - 4.0f * ratio) < 1e-5f
				            || std::abs(SegLength(line) - 1.0f) < 1e-5f);
			}
			EXPECT_EQ(edges, 4u);
			EXPECT_EQ(directions, 1u);
		}
	}
	scene.selections.Select(light.get(), false);
	m_vp.MarkOverlaysDirty();
	m_vp.RebuildOverlays(scene);
	EXPECT_EQ(CountSegments(m_vp.GizmoList(), PackOverlayColor(glm::vec4(1.0f, 0.55f, 0.0f, 1.0f))), 5u);
}

TEST_F(GizmoDrawBuilderTest, CameraFrustum_UsesViewDirectionFovAndAspect)
{
	Editor editor(nullptr);
	editor.Initialize();
	editor.NewScene();
	editor.CreateDefaultScene("res/obj/sphere.obj");
	ASSERT_EQ(editor.GetScene().cam_list.size(), 1u);
	auto camera = editor.GetScene().cam_list.begin()->second;
	Scene scene;
	scene.UseCamera(camera);
	const auto checkFrustum = [&]() {
		m_vp.MarkOverlaysDirty();
		m_vp.RebuildOverlays(scene);
		const auto& lines = m_vp.GizmoList().segments;
		ASSERT_EQ(lines.size(), 10u);
		const glm::vec3 forward = glm::normalize(camera->cam_tar - camera->GetPosition());
		glm::vec3 center(0.0f);
		for (size_t i = 0; i < 8; i += 2)
		{
			EXPECT_LT(glm::length(lines[i].a - camera->GetPosition()), 1e-5f);
			EXPECT_GT(glm::dot(lines[i].b - camera->GetPosition(), forward), 0.0f)
				<< "The frustum must face the look-at target, not extend behind the camera";
			const glm::vec4 corner = camera->GetViewMatrix() * glm::vec4(lines[i].b, 1.0f);
			EXPECT_NEAR(corner.z, -1.0f, 1e-5f);
			EXPECT_NEAR(std::abs(corner.y), std::tan(glm::radians(camera->cam_pers * 0.5f)), 1e-5f);
			EXPECT_NEAR(std::abs(corner.x), camera->cam_w / camera->cam_h * std::abs(corner.y), 1e-5f);
			const glm::vec4 clip = camera->GetProjectionMatrix() * corner;
			EXPECT_GT(clip.w, 0.0f);
			EXPECT_NEAR(std::abs(clip.x / clip.w), 1.0f, 1e-5f);
			EXPECT_NEAR(std::abs(clip.y / clip.w), 1.0f, 1e-5f);
			center += lines[i].b * 0.25f;
		}
		EXPECT_LT(glm::length(center - camera->GetPosition() - forward), 1e-5f);
	};
	checkFrustum(); // Actual starter camera and target from Editor::CreateDefaultScene.
	camera->SetPosition(glm::vec3(2.0f, 1.0f, 3.0f));
	camera->SetTarPos(glm::vec3(-1.0f, 2.0f, 0.0f));
	camera->ChangeCamRatio(2.0f, 1.0f);
	checkFrustum();
	// Looking through a scene camera must not draw its own frame over the image.
	m_vp.SetCamera(camera.get());
	m_vp.MarkOverlaysDirty();
	m_vp.RebuildOverlays(scene);
	EXPECT_TRUE(m_vp.GizmoList().Empty());
}

TEST_F(GizmoDrawBuilderTest, SceneGizmos_FollowViewportVisibilityAndDisappearOnRemoval)
{
	ResourceManager resources;
	Scene scene;
	auto light = resources.Load<Light>(POINTLIGHT);
	light->SetRadius(0.5f);
	light->is_rendered = false;
	scene.UseLight(light);
	m_vp.RebuildOverlays(scene);
	EXPECT_FALSE(m_vp.GizmoList().Empty()) << "Render visibility does not hide editor aids";

	light->is_viewport = false;
	m_vp.MarkOverlaysDirty();
	m_vp.RebuildOverlays(scene);
	EXPECT_TRUE(m_vp.GizmoList().Empty());

	light->is_viewport = true;
	m_vp.MarkOverlaysDirty();
	m_vp.RebuildOverlays(scene);
	ASSERT_FALSE(m_vp.GizmoList().Empty());
	scene.ClearObjects();
	m_vp.MarkOverlaysDirty();
	m_vp.RebuildOverlays(scene);
	EXPECT_TRUE(m_vp.GizmoList().Empty());
}

// ===========================================================================
// A. The dirty gate — contract 1
// ===========================================================================


/**
 * @test A clean builder ignores everything, and MarkDirty is what lets it through.
 *
 * The half of contract 1 that keeps every other test in this file honest: if Rebuild
 * were to run unconditionally, none of them would be testing the dirty flag at all,
 * and in the app a missing MarkDirty would be invisible rather than a frozen guide.
 */
TEST_F(GizmoDrawBuilderTest, ACleanBuilderIgnoresEveryChangeUntilMarkedDirty)
{
	EXPECT_TRUE(m_builder.IsDirty());
	EXPECT_TRUE(m_builder.List().Empty());
	const TransformSnapshot live = Anchor();
	m_builder.Rebuild(m_gizmo, m_vp, &live);
	const size_t resting = m_builder.List().segments.size();
	ASSERT_GT(resting, 0u);

	// The selection is gone: the list would be empty if this rebuild ran.
	m_builder.Rebuild(m_gizmo, m_vp, nullptr);
	EXPECT_EQ(m_builder.List().segments.size(), resting) << "a clean builder is a no-op";

	m_builder.MarkDirty();
	m_builder.Rebuild(m_gizmo, m_vp, nullptr);
	EXPECT_TRUE(m_builder.List().Empty());
}

// ===========================================================================
// B. Nothing to draw is an empty list, never a stale one
// ===========================================================================


/**
 * @test An invalid viewport clears the list instead of leaving the last frame's.
 *
 * This is the state between a scene swap and the first resize, and the guide it would
 * otherwise keep belongs to the previous document.
 */
TEST_F(GizmoDrawBuilderTest, AnInvalidViewportIsAnEmptyList)
{
	const TransformSnapshot live = Anchor();
	m_builder.Rebuild(m_gizmo, m_vp, &live);
	ASSERT_FALSE(m_builder.List().Empty());

	EditorViewport bare;  // no camera, no size
	m_builder.MarkDirty();
	m_builder.Rebuild(m_gizmo, bare, &live);
	EXPECT_TRUE(m_builder.List().Empty());
}

/// @test A pivot behind the eye draws nothing: there is no pixel to size against.
TEST_F(GizmoDrawBuilderTest, APivotBehindTheEyeDrawsNothing)
{
	const TransformSnapshot live = Anchor(glm::vec3(0.0f, -20.0f, 0.0f));
	m_builder.Rebuild(m_gizmo, m_vp, &live);
	EXPECT_TRUE(m_builder.List().Empty());
}

// ===========================================================================
// C. The resting handle — Move with no axis, and nothing else
// ===========================================================================

/**
 * @test The pivot dot is pushed last and sits on the anchor.
 *
 * Depth testing is off and blending is alpha-over, so draw order is the only thing
 * deciding what lands on top: the dot has to be after every line or the guide crosses
 * over it.
 */
TEST_F(GizmoDrawBuilderTest, PivotDotIsPushedLastAndSitsOnTheAnchor)
{
	const TransformSnapshot live = Anchor(glm::vec3(0.5f, 0.0f, -0.25f));
	m_builder.Rebuild(m_gizmo, m_vp, &live);

	ASSERT_FALSE(m_builder.List().points.empty());
	EXPECT_EQ(Pivot().shape, OverlayPointShape::Circle);
	EXPECT_LT(glm::length(Pivot().p - live.position), 1e-5f);
	EXPECT_TRUE((Pivot().flags & OverlayFlag::ScreenSpaceSize) != 0u)
	    << "the dot is a fixed pixel size, not a world-space sphere";
	EXPECT_EQ(m_builder.List().segments.size(), 3u * kMoveGuideSegments);
	EXPECT_EQ(m_builder.List().points.size(), 1u);
}

// ===========================================================================
// D. Where the guide is anchored — contract 3
// ===========================================================================

/**
 * @test A gesture whose target was deleted mid-drag falls back to its own snapshot.
 *
 * The object can go away between two drags of one frame, and the guide must not blink
 * out on the last frame of a delete: an armed gesture is its own anchor of last resort.
 */
TEST_F(GizmoDrawBuilderTest, AnArmedGestureFallsBackToItsSnapshotWhenTheTargetIsGone)
{
	m_target.SetPosition(glm::vec3(2.0f, 0.0f, 0.0f));
	ASSERT_TRUE(m_gizmo.Arm(GizmoMode::Move, kUid, m_target, glm::vec2(kW, kH) * 0.5f));

	m_builder.Rebuild(m_gizmo, m_vp, nullptr);
	ASSERT_FALSE(m_builder.List().Empty());
	EXPECT_LT(glm::length(Pivot().p - glm::vec3(2.0f, 0.0f, 0.0f)), 1e-5f);
}

/// @test While a target exists the guide rides its live position, not the snapshot.
TEST_F(GizmoDrawBuilderTest, TheGuideRidesTheLiveAnchorDuringAMove)
{
	ASSERT_TRUE(m_gizmo.Arm(GizmoMode::Move, kUid, m_target, glm::vec2(kW, kH) * 0.5f));

	const TransformSnapshot live = Anchor(glm::vec3(1.0f, 0.0f, 0.0f));
	m_builder.Rebuild(m_gizmo, m_vp, &live);
	EXPECT_LT(glm::length(Pivot().p - live.position), 1e-5f)
	    << "a translate drags its own handle along with the object";
}

/**
 * @test A Rotate's guide keeps the snapshot's orientation while the object turns.
 *
 * The one case that can tell the two sources apart — Move and Scale never touch the
 * rotation, so for them the live transform and the snapshot agree. Constrained to the
 * gimbal X axis, whose direction is Rz(yaw) * X: at the snapshot's yaw of 0 that is
 * world +X, and at the live yaw of 90 it would be world +Y. A guide that spun with the
 * object would destroy the reference the rotation is being measured against.
 */
TEST_F(GizmoDrawBuilderTest, ARotateGuideDoesNotSpinWithTheObject)
{
	const glm::vec2 cursor = glm::vec2(kW, kH) * 0.5f + glm::vec2(100.0f, 0.0f);
	ASSERT_TRUE(m_gizmo.Arm(GizmoMode::Rotate, kUid, m_target, cursor));
	ASSERT_TRUE(m_gizmo.Constrain(GizmoAxis::X, m_vp, cursor));

	TransformSnapshot live = Anchor();
	live.rotation = glm::vec3(0.0f, 0.0f, 90.0f);  // the drag has turned it a quarter turn
	m_builder.Rebuild(m_gizmo, m_vp, &live);

	const OverlaySegment& line = AxisLine(m_builder.List());
	const glm::vec3 along = glm::normalize(line.b - line.a);
	EXPECT_NEAR(std::abs(along.x), 1.0f, 1e-4f) << "world +X: the snapshot's yaw, not the live one";
}

// ===========================================================================
// E. One constrained axis: the mode's decoration — contract 2
// ===========================================================================

/// @test Move: one line and an arrowhead at each end. Both ends, because a modal
/// constraint is a bidirectional line rather than a one-way grabbable arrow.
TEST_F(GizmoDrawBuilderTest, ConstrainedHandleGeometryReflectsTheActiveGesture)
{
	struct Case { GizmoMode mode; GizmoAxis axis; size_t segments; size_t squares; };
	const glm::vec2 cursor = glm::vec2(kW, kH) * 0.5f + glm::vec2(100.0f, 0.0f);
	const TransformSnapshot live = Anchor();
	for (const Case row : { Case{GizmoMode::Move, GizmoAxis::X, kMoveGuideSegments, 0},
	                        Case{GizmoMode::Scale, GizmoAxis::Z, 1, 2},
	                        Case{GizmoMode::Rotate, GizmoAxis::Z, 1u + kChords, 0} })
	{
		SCOPED_TRACE(static_cast<int>(row.mode));
		ASSERT_TRUE(m_gizmo.Arm(row.mode, kUid, m_target, cursor));
		ASSERT_TRUE(m_gizmo.Constrain(row.axis, m_vp, cursor));
		m_builder.MarkDirty();
		m_builder.Rebuild(m_gizmo, m_vp, &live);
		EXPECT_EQ(m_builder.List().segments.size(), row.segments);
		EXPECT_EQ(CountPoints(m_builder.List(), OverlayPointShape::Square), row.squares);
		EXPECT_EQ(m_builder.List().points.size(), 1u + row.squares);
		m_gizmo.Disarm();
	}
}


// ===========================================================================
// F. No axis chosen: the free gestures — contract 2
// ===========================================================================

/**
 * @test An armed free Move is byte-for-byte the resting handle.
 *
 * Not a coincidence worth asserting for its own sake: the resting handle *is* "Move
 * mode, no axis chosen", so the two share every line of geometry code. If they ever
 * diverge, one of them has grown a special case.
 */
TEST_F(GizmoDrawBuilderTest, AnArmedFreeMoveMatchesTheRestingHandleExactly)
{
	const TransformSnapshot live = Anchor();
	m_builder.Rebuild(m_gizmo, m_vp, &live);
	const GizmoDrawList resting = m_builder.List();
	ASSERT_EQ(resting.segments.size(), 3u * kMoveGuideSegments);

	ASSERT_TRUE(m_gizmo.Arm(GizmoMode::Move, kUid, m_target, glm::vec2(kW, kH) * 0.5f));
	m_builder.MarkDirty();
	m_builder.Rebuild(m_gizmo, m_vp, &live);

	const GizmoDrawList& armed = m_builder.List();
	ASSERT_EQ(armed.segments.size(), resting.segments.size());
	for (size_t i = 0; i < armed.segments.size(); ++i)
	{
		EXPECT_EQ(armed.segments[i].rgba, resting.segments[i].rgba) << "segment " << i;
		EXPECT_FLOAT_EQ(armed.segments[i].width, resting.segments[i].width) << "segment " << i;
	}
}

/// @test A free Scale offers all three axes as boxed guides.
TEST_F(GizmoDrawBuilderTest, AFreeScaleOffersThreeBoxedGuides)
{
	ASSERT_TRUE(m_gizmo.Arm(GizmoMode::Scale, kUid, m_target, glm::vec2(kW, kH) * 0.5f));

	const TransformSnapshot live = Anchor();
	m_builder.Rebuild(m_gizmo, m_vp, &live);

	EXPECT_EQ(m_builder.List().segments.size(), 3u) << "three bare lines";
	EXPECT_EQ(CountPoints(m_builder.List(), OverlayPointShape::Square), 6u) << "two boxes per axis";
	EXPECT_EQ(m_builder.List().points.size(), 7u);
}

/**
 * @test A free Rotate draws four rings: the three gimbal planes plus the view axis.
 *
 * The view ring is the axis a bare R actually turns about, and it is drawn *outside*
 * the other three so it reads as the one enclosing them — Blender's placement. Four
 * rings is also what says no arrowhead crept in: a Move guide would add nine segments
 * that are not chords.
 */
TEST_F(GizmoDrawBuilderTest, FreeRotationEmphasizesTheOuterViewRing)
{
	const TransformSnapshot live = Anchor();
	m_builder.Rebuild(m_gizmo, m_vp, &live);
	const float restingWidth = AxisLine(m_builder.List()).width;

	ASSERT_TRUE(m_gizmo.Arm(GizmoMode::Rotate, kUid, m_target, glm::vec2(kW, kH) * 0.5f));
	m_builder.MarkDirty();
	m_builder.Rebuild(m_gizmo, m_vp, &live);

	const GizmoDrawList& list = m_builder.List();
	EXPECT_EQ(list.segments.size(), 4u * kChords);
	EXPECT_EQ(CountSegments(list, kWhite), kChords)
	    << "one white ring: not one of the three coloured axes";
	EXPECT_EQ(list.points.size(), 1u) << "the pivot: a ring carries its own meaning";

	const float view = RingRadius(list, live.position,
	                             [](const OverlaySegment& s) { return s.rgba == kWhite; });
	const float gimbal = RingRadius(list, live.position,
	                                [](const OverlaySegment& s) { return s.rgba != kWhite; });
	EXPECT_GT(view, gimbal) << "the view ring encloses the three it is offered beside";

	for (const OverlaySegment& s : m_builder.List().segments)
	{
		if (s.rgba == kWhite)
			EXPECT_FLOAT_EQ(s.width, restingWidth) << "the view ring is the live one";
		else
			EXPECT_LT(s.width, restingWidth) << "a gimbal ring is still on offer";
	}
}

// ===========================================================================
// G. Opacity — contract 5
// ===========================================================================

/**
 * @test Nothing the gizmo draws is ever translucent, in any state.
 *
 * Dimming happens in RGB and never in alpha: a translucent guide washes out over
 * bright geometry, which was the first thing to look wrong on screen. The only alpha
 * the gizmo uses is the analytic edge fade OverlayFlag::Smooth applies, and that is
 * antialiasing rather than transparency.
 */
TEST_F(GizmoDrawBuilderTest, EveryPrimitiveIsFullyOpaqueInEveryState)
{
	const TransformSnapshot live = Anchor();
	const glm::vec2 cursor = glm::vec2(kW, kH) * 0.5f + glm::vec2(100.0f, 0.0f);

	m_builder.Rebuild(m_gizmo, m_vp, &live);
	EXPECT_TRUE(AllOpaque(m_builder.List())) << "resting";

	for (const GizmoMode mode : {GizmoMode::Move, GizmoMode::Rotate, GizmoMode::Scale})
	{
		ASSERT_TRUE(m_gizmo.Arm(mode, kUid, m_target, cursor));

		m_builder.MarkDirty();
		m_builder.Rebuild(m_gizmo, m_vp, &live);
		EXPECT_TRUE(AllOpaque(m_builder.List())) << "free, mode " << static_cast<int>(mode);

		ASSERT_TRUE(m_gizmo.Constrain(GizmoAxis::Z, m_vp, cursor));
		m_builder.MarkDirty();
		m_builder.Rebuild(m_gizmo, m_vp, &live);
		EXPECT_TRUE(AllOpaque(m_builder.List())) << "constrained, mode " << static_cast<int>(mode);
	}
}

// ===========================================================================
// H. The pixel budget — contract 4
// ===========================================================================

/**
 * @test Pulling the camera back doubles the guide's world length at double the depth.
 *
 * Which is to say the guide holds its apparent size: every length here is a fixed
 * logical-pixel budget divided by PixelsPerWorldUnit() at the pivot's depth. It is also
 * exactly why a camera change has to mark the builder dirty — the state machine has not
 * moved at all, yet every vertex has.
 */
TEST_F(GizmoDrawBuilderTest, TheGuideGrowsInWorldSpaceAsTheCameraPullsBack)
{
	const TransformSnapshot live = Anchor();
	m_builder.Rebuild(m_gizmo, m_vp, &live);
	const float near5 = SegLength(AxisLine(m_builder.List()));
	ASSERT_GT(near5, 0.0f);

	m_cam.SetPosition(glm::vec3(0.0f, -10.0f, 0.0f));  // twice the distance, same target
	m_builder.MarkDirty();
	m_builder.Rebuild(m_gizmo, m_vp, &live);
	const float far10 = SegLength(AxisLine(m_builder.List()));

	EXPECT_NEAR(far10, near5 * 2.0f, 1e-2f) << "a fixed pixel budget, not a fixed world length";
}
