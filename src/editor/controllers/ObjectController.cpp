/**
 * @file ObjectController.cpp
 * @brief Event-driven pooled-object property handlers.
 *
 * Every handler resolves the event's integer UID against the resource pool and
 * applies one mutation, then routes the consequences through neurus::notify -
 * the shared mutation policy - rather than deciding them locally.
 */

#include "editor/controllers/ObjectController.hpp"
#include <cmath>
#include "core/Log.hpp"

#include <string>
#include <stdexcept>
#include <vector>

#include "editor/controllers/MutationNotify.hpp"
#include "editor/events/EditorEvents.hpp"
#include "editor/events/SceneEvents.hpp"
#include "editor/operations/SceneOperations.hpp"

#include "scene/Camera.hpp"
#include "scene/DebugLine.hpp"
#include "scene/DebugMesh.hpp"
#include "scene/DebugPoints.hpp"
#include "scene/Environment.hpp"
#include "scene/Light.hpp"
#include "scene/Mesh.hpp"
#include "scene/ObjectID.hpp"
#include "scene/Transform.hpp"

namespace {

void RequireEditable(const neurus::ControllerContext& ctx, int uid)
{
	if (ctx.isReadOnly && ctx.isReadOnly(uid))
		throw std::invalid_argument("External object is read-only; Make Local before editing its properties");
}

// ---------------------------------------------------------------------------
// Visibility
// ---------------------------------------------------------------------------

void OnSetVisibility(const neurus::editor::intent::SetVisibility& e, const neurus::ControllerContext& ctx)
{
	auto obj = ctx.resources.Get<neurus::ObjectID>(e.objectUid);
	if (!obj) return;
	if (ctx.isReadOnly && ctx.isReadOnly(e.objectUid))
		throw std::invalid_argument("External object is read-only; Make Local before editing its visibility");

	const neurus::VisibilityState before{ obj->is_viewport, obj->is_rendered };
	obj->SetVisible(e.viewportVisible, e.renderVisible);
	ctx.ops.Submit(std::make_unique<neurus::SetVisibilityOp>(
		obj->GetObjectID(), before, neurus::VisibilityState{ e.viewportVisible, e.renderVisible }));

	// A light's visibility reaches the light dict rather than its entry, which
	// neurus::notify::ObjectMutated knows.
	neurus::notify::ObjectMutated(*obj, ctx.events);
}

// ---------------------------------------------------------------------------
// Transform
// ---------------------------------------------------------------------------

void OnSetPosition(const neurus::editor::intent::SetPosition& e, const neurus::ControllerContext& ctx)
{
	auto obj = ctx.resources.Get<neurus::ObjectID>(e.objectUid);
	if (!obj) return;
	if (ctx.isReadOnly && ctx.isReadOnly(e.objectUid))
		throw std::invalid_argument("External object is read-only; Make Local before editing its transform");
	void* transformPtr = obj->GetTransform();
	if (!transformPtr) return;
	auto* transform = static_cast<neurus::Transform3D*>(transformPtr);

	const glm::vec3 before = transform->GetPosition();
	const glm::vec3 after(e.posX, e.posY, e.posZ);
	transform->SetPosition(after);
	ctx.ops.Submit(std::make_unique<neurus::SetPositionOp>(obj->GetObjectID(), before, after));

	neurus::notify::ObjectMutated(*obj, ctx.events);
}

void OnSetRotation(const neurus::editor::intent::SetRotation& e, const neurus::ControllerContext& ctx)
{
	auto obj = ctx.resources.Get<neurus::ObjectID>(e.objectUid);
	if (!obj) return;
	if (ctx.isReadOnly && ctx.isReadOnly(e.objectUid))
		throw std::invalid_argument("External object is read-only; Make Local before editing its transform");
	void* transformPtr = obj->GetTransform();
	if (!transformPtr) return;
	auto* transform = static_cast<neurus::Transform3D*>(transformPtr);

	const glm::vec3 before = transform->GetRotation();
	const glm::vec3 after(e.rotX, e.rotY, e.rotZ);
	transform->SetRotation(after);
	ctx.ops.Submit(std::make_unique<neurus::SetRotationOp>(obj->GetObjectID(), before, after));

	neurus::notify::ObjectMutated(*obj, ctx.events);
}

void OnSetScale(const neurus::editor::intent::SetScale& e, const neurus::ControllerContext& ctx)
{
	auto obj = ctx.resources.Get<neurus::ObjectID>(e.objectUid);
	if (!obj) return;
	if (ctx.isReadOnly && ctx.isReadOnly(e.objectUid))
		throw std::invalid_argument("External object is read-only; Make Local before editing its transform");
	void* transformPtr = obj->GetTransform();
	if (!transformPtr) return;
	auto* transform = static_cast<neurus::Transform3D*>(transformPtr);

	const glm::vec3 before = transform->GetScale();
	const glm::vec3 after(e.sclX, e.sclY, e.sclZ);
	transform->SetScale(after);
	ctx.ops.Submit(std::make_unique<neurus::SetScaleOp>(obj->GetObjectID(), before, after));

	neurus::notify::ObjectMutated(*obj, ctx.events);
}

void OnRenameObject(const neurus::editor::intent::RenameObject& e,
                              const neurus::ControllerContext& ctx)
{
	auto obj = ctx.resources.Get<neurus::ObjectID>(e.objectUid);
	if (!obj) return;
	if (ctx.isReadOnly && ctx.isReadOnly(e.objectUid))
		throw std::invalid_argument("External object is read-only; Make Local before renaming");

	const std::string before = obj->o_name;
	const std::string unique = ctx.resources.SetName(e.objectUid, e.name);
	const std::string after = unique.empty() ? e.name : unique;
	if (after == before)
		return;

	obj->o_name = after;
	ctx.ops.Submit(std::make_unique<neurus::SetNameOp>(e.objectUid, before, after));
	neurus::notify::Mutated(ctx.events);
}

// ---------------------------------------------------------------------------
// Camera properties
// ---------------------------------------------------------------------------

void OnSetCameraTarget(const neurus::editor::intent::SetCameraTarget& e, const neurus::ControllerContext& ctx)
{
	// Resolved through the resource pool, not the scene's camera list: the viewport
	// camera is pooled but is not scene content, so a scene-scoped lookup would drop
	// every property edit addressed to it.
	auto cam = ctx.resources.Get<neurus::Camera>(e.objectUid);
	if (!cam) return;
	if (ctx.isReadOnly && ctx.isReadOnly(e.objectUid))
		throw std::invalid_argument("External camera is read-only; Make Local before editing its properties");

	const glm::vec3 pos = cam->GetPosition();
	const glm::vec3 before = cam->cam_tar;
	const glm::vec3 after(e.targetX, e.targetY, e.targetZ);
	cam->SetTarPos(after);
	// Fold target edits into the coupled camera pose op (position unchanged) so
	// the panel and viewport navigation share one undoable "Camera Transform".
	ctx.ops.Submit(std::make_unique<neurus::CameraTransformOp>(
		cam->GetObjectID(),
		neurus::CameraPose{ pos, before },
		neurus::CameraPose{ pos, after }));
	neurus::notify::Mutated(ctx.events);
}

void OnSetCameraFov(const neurus::editor::intent::SetCameraFov& e, const neurus::ControllerContext& ctx)
{
	// Pool lookup, not the scene camera list - see OnSetCameraTarget().
	auto cam = ctx.resources.Get<neurus::Camera>(e.objectUid);
	if (!cam) return;
	if (ctx.isReadOnly && ctx.isReadOnly(e.objectUid))
		throw std::invalid_argument("External camera is read-only; Make Local before editing its properties");

	const float before = cam->cam_pers;
	cam->ChangeCamPersp(e.fov);
	ctx.ops.Submit(std::make_unique<neurus::CameraFovOp>(cam->GetObjectID(), before, e.fov));
	neurus::notify::Mutated(ctx.events);
}

void OnSetCameraPose(const neurus::editor::intent::SetCameraPose& e, const neurus::ControllerContext& ctx)
{
	// Pool lookup, not the scene camera list - see OnSetCameraTarget().
	auto cam = ctx.resources.Get<neurus::Camera>(e.objectUid);
	if (!cam) return;
	if (ctx.isReadOnly && ctx.isReadOnly(e.objectUid))
		throw std::invalid_argument("External camera is read-only; Make Local before editing its pose");

	// One path for a live absolute-pose write (a script setting Camera.position)
	// and the replay of CameraTransformOp: capture the before pose, apply the
	// new one, then record it. The Replaying guard inside Submit() suppresses
	// the recording a replay re-enters here with, so this cannot double-record.
	const neurus::CameraPose before{ cam->GetPosition(), cam->cam_tar };
	const neurus::CameraPose after{ glm::vec3(e.posX, e.posY, e.posZ),
	                                glm::vec3(e.tarX, e.tarY, e.tarZ) };
	cam->SetPosition(after.position);
	cam->SetTarPos(after.target);
	ctx.ops.Submit(std::make_unique<neurus::CameraTransformOp>(cam->GetObjectID(), before, after));
	neurus::notify::Mutated(ctx.events);
}

// ---------------------------------------------------------------------------
// Mesh properties
// ---------------------------------------------------------------------------

void OnSetMeshShadow(const neurus::editor::intent::SetMeshShadow& e, const neurus::ControllerContext& ctx)
{
	auto mesh = ctx.resources.Get<neurus::Mesh>(e.objectUid);
	if (!mesh) return;
	if (ctx.isReadOnly && ctx.isReadOnly(e.objectUid))
		throw std::invalid_argument("External mesh is read-only; Make Local before editing its properties");

	const bool before = mesh->using_shadow;
	mesh->EnableShadow(e.enabled);
	ctx.ops.Submit(std::make_unique<neurus::SetMeshShadowOp>(mesh->GetObjectID(), before, e.enabled));
	neurus::notify::Mutated(ctx.events);
}

void OnSetMeshMaterial(const neurus::editor::intent::SetMeshMaterial& e, const neurus::ControllerContext& ctx)
{
	auto mesh = ctx.resources.Get<neurus::Mesh>(e.objectUid);
	if (!mesh) return;
	if (ctx.isReadOnly && ctx.isReadOnly(e.objectUid))
		throw std::invalid_argument("External mesh is read-only; Make Local before editing its properties");

	const bool before = mesh->using_material;
	mesh->EnableMaterial(e.enabled);
	ctx.ops.Submit(std::make_unique<neurus::SetMeshMaterialOp>(mesh->GetObjectID(), before, e.enabled));
	neurus::notify::Mutated(ctx.events);
}

// ---------------------------------------------------------------------------
// Light properties
// ---------------------------------------------------------------------------

void OnSetLightPower(const neurus::editor::intent::SetLightPower& e, const neurus::ControllerContext& ctx)
{
	auto light = ctx.resources.Get<neurus::Light>(e.objectUid);
	if (!light) return;
	if (ctx.isReadOnly && ctx.isReadOnly(e.objectUid))
		throw std::invalid_argument("External light is read-only; Make Local before editing its properties");

	const float before = light->light_power;
	light->SetPower(e.power);
	ctx.ops.Submit(std::make_unique<neurus::SetLightPowerOp>(light->GetObjectID(), before, e.power));
	neurus::notify::LightStructChanged(e.objectUid, ctx.events);
}

void OnSetLightColor(const neurus::editor::intent::SetLightColor& e, const neurus::ControllerContext& ctx)
{
	auto light = ctx.resources.Get<neurus::Light>(e.objectUid);
	if (!light) return;
	if (ctx.isReadOnly && ctx.isReadOnly(e.objectUid))
		throw std::invalid_argument("External light is read-only; Make Local before editing its properties");

	const glm::vec3 before = light->light_color;
	const glm::vec3 after(e.r, e.g, e.b);
	light->SetColor(after);
	ctx.ops.Submit(std::make_unique<neurus::SetLightColorOp>(light->GetObjectID(), before, after));
	neurus::notify::LightStructChanged(e.objectUid, ctx.events);
}

void OnSetLightRadius(const neurus::editor::intent::SetLightRadius& e, const neurus::ControllerContext& ctx)
{
	auto light = ctx.resources.Get<neurus::Light>(e.objectUid);
	if (!light) return;
	if (ctx.isReadOnly && ctx.isReadOnly(e.objectUid))
		throw std::invalid_argument("External light is read-only; Make Local before editing its properties");

	const float before = light->light_radius;
	light->SetRadius(e.radius);
	ctx.ops.Submit(std::make_unique<neurus::SetLightRadiusOp>(light->GetObjectID(), before, e.radius));
	neurus::notify::LightStructChanged(e.objectUid, ctx.events);
}

void OnSetLightShadow(const neurus::editor::intent::SetLightShadow& e, const neurus::ControllerContext& ctx)
{
	auto light = ctx.resources.Get<neurus::Light>(e.objectUid);
	if (!light) return;
	if (ctx.isReadOnly && ctx.isReadOnly(e.objectUid))
		throw std::invalid_argument("External light is read-only; Make Local before editing its properties");

	const bool before = light->use_shadow;
	light->SetShadow(e.enabled);
	ctx.ops.Submit(std::make_unique<neurus::SetLightShadowOp>(light->GetObjectID(), before, e.enabled));
	neurus::notify::LightingRebuilt(ctx.events);

	// Enabling shadow requires the LightGPU (shadow depth maps) to exist; it
	// was never uploaded if the light was shadowless at load/add time.
	if (e.enabled)
		ctx.events.Emit(neurus::editor::event::SceneObjectGpuUploadRequested{e.objectUid});
}

void OnSetLightCutoff(const neurus::editor::intent::SetLightCutoff& e, const neurus::ControllerContext& ctx)
{
	auto light = ctx.resources.Get<neurus::Light>(e.objectUid);
	if (!light) return;
	if (ctx.isReadOnly && ctx.isReadOnly(e.objectUid))
		throw std::invalid_argument("External light is read-only; Make Local before editing its properties");

	const float before = light->spot_cutoff;
	light->SetCutoff(e.cutoff);
	ctx.ops.Submit(std::make_unique<neurus::SetLightCutoffOp>(light->GetObjectID(), before, e.cutoff));
	neurus::notify::LightStructChanged(e.objectUid, ctx.events);
}

void OnSetLightRatio(const neurus::editor::intent::SetLightRatio& e, const neurus::ControllerContext& ctx)
{
	auto light = ctx.resources.Get<neurus::Light>(e.objectUid);
	if (!light || light->light_type != neurus::AREALIGHT) return;
	if (ctx.isReadOnly && ctx.isReadOnly(e.objectUid))
		throw std::invalid_argument("External light is read-only; Make Local before editing its properties");
	if (!std::isfinite(e.ratio) || e.ratio <= 0.0f)
	{
		NEURUS_ERR("Area light ratio must be finite and positive");
		return;
	}
	const float before = light->area_ratio;
	light->SetRatio(e.ratio);
	ctx.ops.Submit(std::make_unique<neurus::SetLightRatioOp>(light->GetObjectID(), before, e.ratio));
	neurus::notify::LightStructChanged(e.objectUid, ctx.events);
}

void OnSetLightOuterCutoff(const neurus::editor::intent::SetLightOuterCutoff& e, const neurus::ControllerContext& ctx)
{
	auto light = ctx.resources.Get<neurus::Light>(e.objectUid);
	if (!light) return;
	if (ctx.isReadOnly && ctx.isReadOnly(e.objectUid))
		throw std::invalid_argument("External light is read-only; Make Local before editing its properties");

	const float before = light->spot_outer_cutoff;
	light->SetOuterCutoff(e.outerCutoff);
	ctx.ops.Submit(std::make_unique<neurus::SetLightOuterCutoffOp>(light->GetObjectID(), before, e.outerCutoff));
	neurus::notify::LightStructChanged(e.objectUid, ctx.events);
}

// ---------------------------------------------------------------------------
// Environment properties
// ---------------------------------------------------------------------------

void OnSetEnvironmentIntensity(const neurus::editor::intent::SetEnvironmentIntensity& e,
                                   const neurus::ControllerContext& ctx)
{
	auto env = ctx.resources.Get<neurus::Environment>(e.objectUid);
	if (!env) return;
	if (ctx.isReadOnly && ctx.isReadOnly(e.objectUid))
		throw std::invalid_argument("External environment is read-only; Make Local before editing its properties");

	const float before = env->GetIntensity();
	env->SetIntensity(e.intensity);
	ctx.ops.Submit(std::make_unique<neurus::SetEnvIntensityOp>(env->GetObjectID(), before, e.intensity));
	neurus::notify::Mutated(ctx.events);
}

void OnSetEnvironmentRotation(const neurus::editor::intent::SetEnvironmentRotation& e,
                                  const neurus::ControllerContext& ctx)
{
	auto env = ctx.resources.Get<neurus::Environment>(e.objectUid);
	if (!env) return;
	if (ctx.isReadOnly && ctx.isReadOnly(e.objectUid))
		throw std::invalid_argument("External environment is read-only; Make Local before editing its properties");

	const float before = env->GetRotation();
	env->SetRotation(e.rotation);
	ctx.ops.Submit(std::make_unique<neurus::SetEnvRotationOp>(env->GetObjectID(), before, e.rotation));
	neurus::notify::Mutated(ctx.events);
}

// ---------------------------------------------------------------------------
// Debug object properties
// ---------------------------------------------------------------------------
//
// Editing any of these is only visible after the overlay is re-flattened, which
// is why every handler here ends in neurus::notify::Mutated().

/**
 * @brief Applies `fn` to whichever pooled debug object `uid` names.
 * @return true if the UID named a pooled debug object.
 *
 * The three debug types all expose color / opacity / x-ray (they share ObjectID
 * and Transform3D), but no shared base declares those knobs, so `fn` is a generic
 * lambda and the three pool lookups stay in one place. Type-specific knobs skip
 * this and resolve their own type directly.
 */
template <typename Fn>
bool ForDebugObject(const neurus::IResourceLookup& resources, int uid, Fn&& fn)
{
	if (auto line = resources.Get<neurus::DebugLine>(uid))
	{
		fn(*line);
		return true;
	}
	if (auto points = resources.Get<neurus::DebugPoints>(uid))
	{
		fn(*points);
		return true;
	}
	if (auto mesh = resources.Get<neurus::DebugMesh>(uid))
	{
		fn(*mesh);
		return true;
	}
	return false;
}

void OnSetDebugColor(const neurus::editor::intent::SetDebugColor& e, const neurus::ControllerContext& ctx)
{
	RequireEditable(ctx, e.objectUid);
	const glm::vec4 after(e.r, e.g, e.b, e.a);
	const bool found = ForDebugObject(ctx.resources, e.objectUid, [&](auto& obj) {
		const glm::vec4 before = obj.GetColor();
		obj.SetColor(after);
		ctx.ops.Submit(std::make_unique<neurus::SetDebugColorOp>(obj.GetObjectID(), before, after));
	});
	if (found) neurus::notify::Mutated(ctx.events);
}

void OnSetDebugOpacity(const neurus::editor::intent::SetDebugOpacity& e, const neurus::ControllerContext& ctx)
{
	RequireEditable(ctx, e.objectUid);
	const bool found = ForDebugObject(ctx.resources, e.objectUid, [&](auto& obj) {
		const float before = obj.GetOpacity();
		obj.SetOpacity(e.opacity);
		ctx.ops.Submit(std::make_unique<neurus::SetDebugOpacityOp>(obj.GetObjectID(), before, e.opacity));
	});
	if (found) neurus::notify::Mutated(ctx.events);
}

void OnSetDebugXRay(const neurus::editor::intent::SetDebugXRay& e, const neurus::ControllerContext& ctx)
{
	RequireEditable(ctx, e.objectUid);
	const bool found = ForDebugObject(ctx.resources, e.objectUid, [&](auto& obj) {
		const bool before = obj.GetXRay();
		obj.SetXRay(e.xray);
		ctx.ops.Submit(std::make_unique<neurus::SetDebugXRayOp>(obj.GetObjectID(), before, e.xray));
	});
	if (found) neurus::notify::Mutated(ctx.events);
}

void OnSetDebugLineWidth(const neurus::editor::intent::SetDebugLineWidth& e, const neurus::ControllerContext& ctx)
{
	RequireEditable(ctx, e.objectUid);
	auto line = ctx.resources.Get<neurus::DebugLine>(e.objectUid);
	if (!line) return;

	const float before = line->GetWidth();
	line->SetWidth(e.width);
	ctx.ops.Submit(std::make_unique<neurus::SetDebugLineWidthOp>(line->GetObjectID(), before, e.width));
	neurus::notify::Mutated(ctx.events);
}

void OnSetDebugLineStipple(const neurus::editor::intent::SetDebugLineStipple& e, const neurus::ControllerContext& ctx)
{
	RequireEditable(ctx, e.objectUid);
	auto line = ctx.resources.Get<neurus::DebugLine>(e.objectUid);
	if (!line) return;

	const bool before = line->GetStipple();
	line->SetStipple(e.stipple);
	ctx.ops.Submit(std::make_unique<neurus::SetDebugStippleOp>(line->GetObjectID(), before, e.stipple));
	neurus::notify::Mutated(ctx.events);
}

void OnSetDebugPointType(const neurus::editor::intent::SetDebugPointType& e, const neurus::ControllerContext& ctx)
{
	RequireEditable(ctx, e.objectUid);
	auto points = ctx.resources.Get<neurus::DebugPoints>(e.objectUid);
	if (!points) return;

	const int before = static_cast<int>(points->GetPointType());
	points->SetPointType(static_cast<neurus::DebugPoints::PointType>(e.pointType));
	ctx.ops.Submit(std::make_unique<neurus::SetDebugPointTypeOp>(points->GetObjectID(), before, e.pointType));
	neurus::notify::Mutated(ctx.events);
}

void OnSetDebugPointScale(const neurus::editor::intent::SetDebugPointScale& e, const neurus::ControllerContext& ctx)
{
	RequireEditable(ctx, e.objectUid);
	auto points = ctx.resources.Get<neurus::DebugPoints>(e.objectUid);
	if (!points) return;

	const float before = points->GetScale();
	points->SetScale(e.scale);
	ctx.ops.Submit(std::make_unique<neurus::SetDebugPointScaleOp>(points->GetObjectID(), before, e.scale));
	neurus::notify::Mutated(ctx.events);
}

void OnSetDebugProjectionMode(const neurus::editor::intent::SetDebugProjectionMode& e,
                                   const neurus::ControllerContext& ctx)
{
	RequireEditable(ctx, e.objectUid);
	auto points = ctx.resources.Get<neurus::DebugPoints>(e.objectUid);
	if (!points) return;

	const int before = points->GetProjectionMode();
	points->SetProjectionMode(e.projectionMode);
	ctx.ops.Submit(
		std::make_unique<neurus::SetDebugProjectionModeOp>(points->GetObjectID(), before, e.projectionMode));
	neurus::notify::Mutated(ctx.events);
}

/**
 * @brief Absolute position-list edit for a DebugLine or DebugPoints.
 *
 * The event carries xyz triples; a trailing partial triple is dropped rather
 * than fabricating a coordinate. DebugMesh has no editable position list, so it
 * is not reachable here.
 */
void OnSetDebugPositions(const neurus::editor::intent::SetDebugPositions& e, const neurus::ControllerContext& ctx)
{
	RequireEditable(ctx, e.objectUid);
	std::vector<glm::vec3> after;
	after.reserve(e.xyz.size() / 3);
	for (size_t i = 0; i + 2 < e.xyz.size(); i += 3)
		after.emplace_back(e.xyz[i], e.xyz[i + 1], e.xyz[i + 2]);

	if (auto line = ctx.resources.Get<neurus::DebugLine>(e.objectUid))
	{
		const std::vector<glm::vec3> before = line->GetVertices();
		line->SetVertices(after);
		ctx.ops.Submit(std::make_unique<neurus::SetDebugPositionsOp>(line->GetObjectID(), before, after));
		neurus::notify::Mutated(ctx.events);
		return;
	}
	if (auto points = ctx.resources.Get<neurus::DebugPoints>(e.objectUid))
	{
		const std::vector<glm::vec3> before = points->GetPoints();
		points->SetPoints(after);
		ctx.ops.Submit(std::make_unique<neurus::SetDebugPositionsOp>(points->GetObjectID(), before, after));
		neurus::notify::Mutated(ctx.events);
	}
}

} // anonymous namespace

namespace neurus {

void ObjectController::Init(ControllerContext& ctx)
{
	// The context is captured BY VALUE so the stored handler lambdas are fully
	// self-contained.
	ctx.events.Subscribe<editor::intent::SetVisibility>([ctx](const editor::intent::SetVisibility& e) { OnSetVisibility(e, ctx); });
	ctx.events.Subscribe<editor::intent::SetPosition>([ctx](const editor::intent::SetPosition& e) { OnSetPosition(e, ctx); });
	ctx.events.Subscribe<editor::intent::SetRotation>([ctx](const editor::intent::SetRotation& e) { OnSetRotation(e, ctx); });
	ctx.events.Subscribe<editor::intent::SetScale>([ctx](const editor::intent::SetScale& e) { OnSetScale(e, ctx); });
	ctx.events.Subscribe<editor::intent::RenameObject>([ctx](const editor::intent::RenameObject& e) {
		OnRenameObject(e, ctx);
	});
	ctx.events.Subscribe<editor::intent::SetCameraTarget>([ctx](const editor::intent::SetCameraTarget& e) { OnSetCameraTarget(e, ctx); });
	ctx.events.Subscribe<editor::intent::SetCameraFov>([ctx](const editor::intent::SetCameraFov& e) { OnSetCameraFov(e, ctx); });
	ctx.events.Subscribe<editor::intent::SetCameraPose>([ctx](const editor::intent::SetCameraPose& e) { OnSetCameraPose(e, ctx); });
	ctx.events.Subscribe<editor::intent::SetMeshShadow>([ctx](const editor::intent::SetMeshShadow& e) { OnSetMeshShadow(e, ctx); });
	ctx.events.Subscribe<editor::intent::SetMeshMaterial>([ctx](const editor::intent::SetMeshMaterial& e) { OnSetMeshMaterial(e, ctx); });
	ctx.events.Subscribe<editor::intent::SetLightPower>([ctx](const editor::intent::SetLightPower& e) { OnSetLightPower(e, ctx); });
	ctx.events.Subscribe<editor::intent::SetLightColor>([ctx](const editor::intent::SetLightColor& e) { OnSetLightColor(e, ctx); });
	ctx.events.Subscribe<editor::intent::SetLightRadius>([ctx](const editor::intent::SetLightRadius& e) { OnSetLightRadius(e, ctx); });
	ctx.events.Subscribe<editor::intent::SetLightShadow>([ctx](const editor::intent::SetLightShadow& e) { OnSetLightShadow(e, ctx); });
	ctx.events.Subscribe<editor::intent::SetLightCutoff>([ctx](const editor::intent::SetLightCutoff& e) { OnSetLightCutoff(e, ctx); });
	ctx.events.Subscribe<editor::intent::SetLightRatio>(
		[ctx](const editor::intent::SetLightRatio& e) { OnSetLightRatio(e, ctx); });
	ctx.events.Subscribe<editor::intent::SetLightOuterCutoff>(
		[ctx](const editor::intent::SetLightOuterCutoff& e) { OnSetLightOuterCutoff(e, ctx); });
	ctx.events.Subscribe<editor::intent::SetEnvironmentIntensity>(
		[ctx](const editor::intent::SetEnvironmentIntensity& e) { OnSetEnvironmentIntensity(e, ctx); });
	ctx.events.Subscribe<editor::intent::SetEnvironmentRotation>(
		[ctx](const editor::intent::SetEnvironmentRotation& e) { OnSetEnvironmentRotation(e, ctx); });
	ctx.events.Subscribe<editor::intent::SetDebugColor>([ctx](const editor::intent::SetDebugColor& e) { OnSetDebugColor(e, ctx); });
	ctx.events.Subscribe<editor::intent::SetDebugOpacity>([ctx](const editor::intent::SetDebugOpacity& e) { OnSetDebugOpacity(e, ctx); });
	ctx.events.Subscribe<editor::intent::SetDebugXRay>([ctx](const editor::intent::SetDebugXRay& e) { OnSetDebugXRay(e, ctx); });
	ctx.events.Subscribe<editor::intent::SetDebugLineWidth>(
		[ctx](const editor::intent::SetDebugLineWidth& e) { OnSetDebugLineWidth(e, ctx); });
	ctx.events.Subscribe<editor::intent::SetDebugLineStipple>(
		[ctx](const editor::intent::SetDebugLineStipple& e) { OnSetDebugLineStipple(e, ctx); });
	ctx.events.Subscribe<editor::intent::SetDebugPointType>(
		[ctx](const editor::intent::SetDebugPointType& e) { OnSetDebugPointType(e, ctx); });
	ctx.events.Subscribe<editor::intent::SetDebugPointScale>(
		[ctx](const editor::intent::SetDebugPointScale& e) { OnSetDebugPointScale(e, ctx); });
	ctx.events.Subscribe<editor::intent::SetDebugProjectionMode>(
		[ctx](const editor::intent::SetDebugProjectionMode& e) { OnSetDebugProjectionMode(e, ctx); });
	ctx.events.Subscribe<editor::intent::SetDebugPositions>(
		[ctx](const editor::intent::SetDebugPositions& e) { OnSetDebugPositions(e, ctx); });
}

} // namespace neurus
