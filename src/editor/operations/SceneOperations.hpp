/**
 * @file SceneOperations.hpp
 * @brief Concrete undoable operations for scene property/transform edits.
 *
 * Each edit is a reversible before/after transition built on TransitionOp:
 * it stores the target UID plus absolute values, and replays by dispatching the
 * same scene event the UI would emit. A concrete class supplies only MakeEvent()
 * and kLabel; controllers construct the matching op directly.
 */

#pragma once

#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <cereal/types/vector.hpp>
#include <cereal/types/string.hpp>

#include "glm/glm.hpp"

#include "core/Serialize.hpp"
#include "editor/events/SceneEvents.hpp"
#include "editor/operations/Operation.hpp"
#include "scene/GlmSerialization.hpp"

namespace neurus {

/** @brief Viewport + render visibility pair (value carried by SetVisibilityOp). */
struct VisibilityState
{
	bool viewportVisible = true;
	bool renderVisible = true;

	template<class Archive>
	void serialize(Archive& ar)
	{
		ar(cereal::make_nvp("viewportVisible", viewportVisible),
		   cereal::make_nvp("renderVisible", renderVisible));
	}
};

/** @brief Camera pose endpoint: position + look-at target (value for CameraTransformOp). */
struct CameraPose
{
	glm::vec3 position{ 0.0f };
	glm::vec3 target{ 0.0f };

	template<class Archive>
	void serialize(Archive& ar)
	{
		ar(cereal::make_nvp("position", position),
		   cereal::make_nvp("target", target));
	}
};

/** @brief Absolute light-power edit. */
class SetLightPowerOp : public TransitionOp<SetLightPowerOp, editor::intent::SetLightPower, float>
{
public:
	using TransitionOp::TransitionOp;
	static constexpr const char* kLabel = "Set Light Power";

	editor::intent::SetLightPower MakeEvent(int o, const float& v) const
	{
		return editor::intent::SetLightPower{ o, v };
	}
};

/** @brief Absolute light-color edit. */
class SetLightColorOp : public TransitionOp<SetLightColorOp, editor::intent::SetLightColor, glm::vec3>
{
public:
	using TransitionOp::TransitionOp;
	static constexpr const char* kLabel = "Set Light Color";

	editor::intent::SetLightColor MakeEvent(int o, const glm::vec3& v) const
	{
		return editor::intent::SetLightColor{ o, v.r, v.g, v.b };
	}
};

/** @brief Absolute light-shadow toggle. */
class SetLightShadowOp : public TransitionOp<SetLightShadowOp, editor::intent::SetLightShadow, bool>
{
public:
	using TransitionOp::TransitionOp;
	static constexpr const char* kLabel = "Toggle Light Shadow";

	editor::intent::SetLightShadow MakeEvent(int o, const bool& v) const
	{
		return editor::intent::SetLightShadow{ o, v };
	}
};

/** @brief Absolute position edit. */
class SetPositionOp : public TransitionOp<SetPositionOp, editor::intent::SetPosition, glm::vec3>
{
public:
	using TransitionOp::TransitionOp;
	static constexpr const char* kLabel = "Move";

	editor::intent::SetPosition MakeEvent(int o, const glm::vec3& v) const
	{
		return editor::intent::SetPosition{ o, v.x, v.y, v.z };
	}
};

/** @brief Absolute rotation edit. */
class SetRotationOp : public TransitionOp<SetRotationOp, editor::intent::SetRotation, glm::vec3>
{
public:
	using TransitionOp::TransitionOp;
	static constexpr const char* kLabel = "Rotate";

	editor::intent::SetRotation MakeEvent(int o, const glm::vec3& v) const
	{
		return editor::intent::SetRotation{ o, v.x, v.y, v.z };
	}
};

/** @brief Absolute scale edit. */
class SetScaleOp : public TransitionOp<SetScaleOp, editor::intent::SetScale, glm::vec3>
{
public:
	using TransitionOp::TransitionOp;
	static constexpr const char* kLabel = "Scale";

	editor::intent::SetScale MakeEvent(int o, const glm::vec3& v) const
	{
		return editor::intent::SetScale{ o, v.x, v.y, v.z };
	}
};

/** @brief Absolute display-name edit. */
class SetNameOp : public TransitionOp<SetNameOp, editor::intent::RenameObject, std::string>
{
public:
	using TransitionOp::TransitionOp;
	static constexpr const char* kLabel = "Rename";

	editor::intent::RenameObject MakeEvent(int o, const std::string& v) const
	{
		return editor::intent::RenameObject{ o, v };
	}
};

/** @brief Absolute visibility edit (viewport + render flags). */
class SetVisibilityOp : public TransitionOp<SetVisibilityOp, editor::intent::SetVisibility, VisibilityState>
{
public:
	using TransitionOp::TransitionOp;
	static constexpr const char* kLabel = "Set Visibility";

	editor::intent::SetVisibility MakeEvent(int o, const VisibilityState& v) const
	{
		return editor::intent::SetVisibility{ o, v.viewportVisible, v.renderVisible };
	}
};

/** @brief Absolute light-radius edit. */
class SetLightRadiusOp : public TransitionOp<SetLightRadiusOp, editor::intent::SetLightRadius, float>
{
public:
	using TransitionOp::TransitionOp;
	static constexpr const char* kLabel = "Set Light Radius";

	editor::intent::SetLightRadius MakeEvent(int o, const float& v) const
	{
		return editor::intent::SetLightRadius{ o, v };
	}
};

/** @brief Absolute spot-light cutoff edit. */
class SetLightCutoffOp : public TransitionOp<SetLightCutoffOp, editor::intent::SetLightCutoff, float>
{
public:
	using TransitionOp::TransitionOp;
	static constexpr const char* kLabel = "Set Light Cutoff";

	editor::intent::SetLightCutoff MakeEvent(int o, const float& v) const
	{
		return editor::intent::SetLightCutoff{ o, v };
	}
};

/** @brief Absolute spot-light outer-cutoff edit. */
class SetLightOuterCutoffOp : public TransitionOp<SetLightOuterCutoffOp, editor::intent::SetLightOuterCutoff, float>
{
public:
	using TransitionOp::TransitionOp;
	static constexpr const char* kLabel = "Set Light Outer Cutoff";

	editor::intent::SetLightOuterCutoff MakeEvent(int o, const float& v) const
	{
		return editor::intent::SetLightOuterCutoff{ o, v };
	}
};

/** @brief Absolute area-light aspect ratio edit. */
class SetLightRatioOp : public TransitionOp<SetLightRatioOp, editor::intent::SetLightRatio, float>
{
public:
	using TransitionOp::TransitionOp;
	static constexpr const char* kLabel = "Set Light Ratio";
	editor::intent::SetLightRatio MakeEvent(int o, const float& v) const
	{
		return editor::intent::SetLightRatio{o, v};
	}
};

/** @brief Absolute mesh shadow-casting toggle. */
class SetMeshShadowOp : public TransitionOp<SetMeshShadowOp, editor::intent::SetMeshShadow, bool>
{
public:
	using TransitionOp::TransitionOp;
	static constexpr const char* kLabel = "Toggle Mesh Shadow";

	editor::intent::SetMeshShadow MakeEvent(int o, const bool& v) const
	{
		return editor::intent::SetMeshShadow{ o, v };
	}
};

/** @brief Absolute mesh material toggle. */
class SetMeshMaterialOp : public TransitionOp<SetMeshMaterialOp, editor::intent::SetMeshMaterial, bool>
{
public:
	using TransitionOp::TransitionOp;
	static constexpr const char* kLabel = "Toggle Mesh Material";

	editor::intent::SetMeshMaterial MakeEvent(int o, const bool& v) const
	{
		return editor::intent::SetMeshMaterial{ o, v };
	}
};

/** @brief Absolute environment IBL-intensity edit. */
class SetEnvIntensityOp : public TransitionOp<SetEnvIntensityOp, editor::intent::SetEnvironmentIntensity, float>
{
public:
	using TransitionOp::TransitionOp;
	static constexpr const char* kLabel = "Set Environment Intensity";

	editor::intent::SetEnvironmentIntensity MakeEvent(int o, const float& v) const
	{
		return editor::intent::SetEnvironmentIntensity{ o, v };
	}
};

/** @brief Absolute environment rotation edit. */
class SetEnvRotationOp : public TransitionOp<SetEnvRotationOp, editor::intent::SetEnvironmentRotation, float>
{
public:
	using TransitionOp::TransitionOp;
	static constexpr const char* kLabel = "Set Environment Rotation";

	editor::intent::SetEnvironmentRotation MakeEvent(int o, const float& v) const
	{
		return editor::intent::SetEnvironmentRotation{ o, v };
	}
};

// ---------------------------------------------------------------------------
// Debug object properties
// ---------------------------------------------------------------------------
//
// One op per knob, like every property above. The three debug types share these
// ops because they share the events; the controller resolves the UID against
// whichever debug pool holds it, so an op never needs to know which.

/** @brief Absolute debug tint edit (RGBA). */
class SetDebugColorOp : public TransitionOp<SetDebugColorOp, editor::intent::SetDebugColor, glm::vec4>
{
public:
	using TransitionOp::TransitionOp;
	static constexpr const char* kLabel = "Set Debug Color";

	editor::intent::SetDebugColor MakeEvent(int o, const glm::vec4& v) const
	{
		return editor::intent::SetDebugColor{ o, v.r, v.g, v.b, v.a };
	}
};

/** @brief Absolute debug opacity edit. */
class SetDebugOpacityOp : public TransitionOp<SetDebugOpacityOp, editor::intent::SetDebugOpacity, float>
{
public:
	using TransitionOp::TransitionOp;
	static constexpr const char* kLabel = "Set Debug Opacity";

	editor::intent::SetDebugOpacity MakeEvent(int o, const float& v) const
	{
		return editor::intent::SetDebugOpacity{ o, v };
	}
};

/** @brief Absolute debug x-ray toggle. */
class SetDebugXRayOp : public TransitionOp<SetDebugXRayOp, editor::intent::SetDebugXRay, bool>
{
public:
	using TransitionOp::TransitionOp;
	static constexpr const char* kLabel = "Toggle Debug X-Ray";

	editor::intent::SetDebugXRay MakeEvent(int o, const bool& v) const
	{
		return editor::intent::SetDebugXRay{ o, v };
	}
};

/** @brief Absolute debug-line width edit. */
class SetDebugLineWidthOp : public TransitionOp<SetDebugLineWidthOp, editor::intent::SetDebugLineWidth, float>
{
public:
	using TransitionOp::TransitionOp;
	static constexpr const char* kLabel = "Set Debug Line Width";

	editor::intent::SetDebugLineWidth MakeEvent(int o, const float& v) const
	{
		return editor::intent::SetDebugLineWidth{ o, v };
	}
};

/** @brief Absolute debug-line stipple toggle. */
class SetDebugStippleOp : public TransitionOp<SetDebugStippleOp, editor::intent::SetDebugLineStipple, bool>
{
public:
	using TransitionOp::TransitionOp;
	static constexpr const char* kLabel = "Toggle Debug Stipple";

	editor::intent::SetDebugLineStipple MakeEvent(int o, const bool& v) const
	{
		return editor::intent::SetDebugLineStipple{ o, v };
	}
};

/** @brief Absolute point-sprite shape edit. */
class SetDebugPointTypeOp : public TransitionOp<SetDebugPointTypeOp, editor::intent::SetDebugPointType, int>
{
public:
	using TransitionOp::TransitionOp;
	static constexpr const char* kLabel = "Set Debug Point Type";

	editor::intent::SetDebugPointType MakeEvent(int o, const int& v) const
	{
		return editor::intent::SetDebugPointType{ o, v };
	}
};

/** @brief Absolute point-size edit. */
class SetDebugPointScaleOp : public TransitionOp<SetDebugPointScaleOp, editor::intent::SetDebugPointScale, float>
{
public:
	using TransitionOp::TransitionOp;
	static constexpr const char* kLabel = "Set Debug Point Size";

	editor::intent::SetDebugPointScale MakeEvent(int o, const float& v) const
	{
		return editor::intent::SetDebugPointScale{ o, v };
	}
};

/** @brief Absolute point projection-mode edit (screen-space vs world-space size). */
class SetDebugProjectionModeOp
	: public TransitionOp<SetDebugProjectionModeOp, editor::intent::SetDebugProjectionMode, int>
{
public:
	using TransitionOp::TransitionOp;
	static constexpr const char* kLabel = "Set Debug Projection Mode";

	editor::intent::SetDebugProjectionMode MakeEvent(int o, const int& v) const
	{
		return editor::intent::SetDebugProjectionMode{ o, v };
	}
};

/**
 * @brief Absolute replacement of a debug object's position list.
 *
 * Stores both endpoints as whole lists, so one op undoes a coordinate edit, a
 * row insertion and a row removal identically.
 */
class SetDebugPositionsOp
	: public TransitionOp<SetDebugPositionsOp, editor::intent::SetDebugPositions, std::vector<glm::vec3>>
{
public:
	using TransitionOp::TransitionOp;
	static constexpr const char* kLabel = "Edit Debug Positions";

	editor::intent::SetDebugPositions MakeEvent(int o, const std::vector<glm::vec3>& v) const
	{
		std::vector<float> xyz;
		xyz.reserve(v.size() * 3);
		for (const glm::vec3& p : v)
		{
			xyz.push_back(p.x);
			xyz.push_back(p.y);
			xyz.push_back(p.z);
		}
		return editor::intent::SetDebugPositions{ o, std::move(xyz) };
	}
};

/**
 * @brief Absolute camera pose edit (position + target), coarse-grained.
 *
 * Records the coupled camera transform for an orbit / pan / dolly drag and for
 * panel target edits. Non-mergeable: a viewport drag is already bounded by a
 * controller gesture that commits exactly one op on release, so consecutive
 * separate drags stay separate undo entries. Scroll zoom, which has no
 * press/release boundary, uses the mergeable CameraZoomOp instead.
 */
class CameraTransformOp : public TransitionOp<CameraTransformOp, editor::intent::SetCameraPose, CameraPose>
{
public:
	using TransitionOp::TransitionOp;
	static constexpr const char* kLabel = "Camera Transform";

	editor::intent::SetCameraPose MakeEvent(int o, const CameraPose& v) const
	{
		return editor::intent::SetCameraPose{ o,
			v.position.x, v.position.y, v.position.z,
			v.target.x, v.target.y, v.target.z };
	}
};

/**
 * @brief Absolute camera pose edit produced by scroll zoom - mergeable.
 *
 * Same replay semantics as CameraTransformOp, but exposes a per-camera MergeKey
 * so a scroll burst - one op per notch, no gesture boundary - coalesces into a
 * single undo entry. Kept a separate type so the mergeable intent is encoded in
 * the type rather than decided at each call site.
 *
 * The key includes the zoom direction, derived from the stored pose, so changing
 * direction breaks the merge and each run gets its own undo entry.
 */
class CameraZoomOp : public TransitionOp<CameraZoomOp, editor::intent::SetCameraPose, CameraPose>
{
public:
	using TransitionOp::TransitionOp;
	static constexpr const char* kLabel = "Camera Zoom";

	std::string MergeKey() const override
	{
		const float beforeR = glm::length(m_before.position - m_before.target);
		const float afterR  = glm::length(m_after.position - m_after.target);
		const char* dir = afterR < beforeR ? "in" : "out";
		return "camera_zoom:" + std::to_string(m_uid) + ":" + dir;
	}

	editor::intent::SetCameraPose MakeEvent(int o, const CameraPose& v) const
	{
		return editor::intent::SetCameraPose{ o,
			v.position.x, v.position.y, v.position.z,
			v.target.x, v.target.y, v.target.z };
	}
};

/** @brief Absolute camera field-of-view ("Camera Ratio") edit. */
class CameraFovOp : public TransitionOp<CameraFovOp, editor::intent::SetCameraFov, float>
{
public:
	using TransitionOp::TransitionOp;
	static constexpr const char* kLabel = "Camera Ratio";

	std::string MergeKey() const override { return "camera_fov:" + std::to_string(m_uid); }

	editor::intent::SetCameraFov MakeEvent(int o, const float& v) const
	{
		return editor::intent::SetCameraFov{ o, v };
	}
};

/** @brief Absolute selection-set endpoint: ordered selected UIDs + active UID. */
struct SelectionState
{
	std::vector<int> selectedUids; ///< Ordered selected object UIDs.
	int activeUid = 0;             ///< Active object UID (0 = none).
	int graphUid = 0;
	std::vector<std::string> selectedNodes;
	std::string activeNode;
	bool operator==(const SelectionState&) const = default;

	template<class Archive>
	void serialize(Archive& ar)
	{
		ar(cereal::make_nvp("selectedUids", selectedUids),
		   cereal::make_nvp("activeUid", activeUid));
		archive::Optional(ar, CEREAL_NVP(graphUid), CEREAL_NVP(selectedNodes), CEREAL_NVP(activeNode));
	}
};

/**
 * @brief Absolute selection-set edit (select / multi-select / deselect / clear).
 *
 * Selection is scene-level set state, not a per-object flag, so it does not fit
 * TransitionOp: the op stores the full before/after UID lists and replays by
 * dispatching one editor::event::SelectionRestoreRequested event. PreservesRedo() is true, which is safe
 * because operations are absolute state-sets.
 */
class SetSelectionOp : public Operation
{
public:
	SetSelectionOp() = default;

	SetSelectionOp(SelectionState before, SelectionState after)
		: m_before(std::move(before))
		, m_after(std::move(after))
	{}

	void Apply(OperationContext& ctx) override
	{
		ctx.events.Emit(editor::event::SelectionRestoreRequested{m_after.selectedUids, m_after.activeUid, m_after.graphUid,
		                                 m_after.selectedNodes, m_after.activeNode});
	}

	std::unique_ptr<Operation> Inverse() const override
	{
		return std::make_unique<SetSelectionOp>(m_after, m_before);
	}

	std::string Label() const override { return "Select"; }

	bool PreservesRedo() const override { return true; }

	/** @brief Serializes the before/after selection endpoints. */
	template<class Archive>
	void serialize(Archive& ar)
	{
		ar(cereal::make_nvp("before", m_before),
		   cereal::make_nvp("after", m_after));
	}

private:
	SelectionState m_before;
	SelectionState m_after;
};

/**
 * @brief Absolute camera-activation edit (activate / switch / deactivate).
 *
 * The exact shape of SetSelectionOp and for the same reason: activation is
 * scene-level state, not a per-object flag. The op stores the before/after UIDs
 * and replays by dispatching one editor::intent::SetActiveCamera, so undo and redo run the
 * same controller handler a live toggle does. `0` is a first-class value on both
 * ends: the viewport falls back to its own camera.
 *
 * PreservesRedo() is deliberately NOT overridden: switching the view camera is a
 * real document change, so it truncates a pending redo chain.
 */
class SetActiveCameraOp : public Operation
{
public:
	SetActiveCameraOp() = default;

	SetActiveCameraOp(int before, int after)
		: m_before(before)
		, m_after(after)
	{}

	void Apply(OperationContext& ctx) override
	{
		ctx.events.Emit(editor::intent::SetActiveCamera{ m_after });
	}

	std::unique_ptr<Operation> Inverse() const override
	{
		return std::make_unique<SetActiveCameraOp>(m_after, m_before);
	}

	std::string Label() const override { return "Activate Camera"; }

	/** @brief Serializes the before/after activation endpoints. */
	template<class Archive>
	void serialize(Archive& ar)
	{
		ar(cereal::make_nvp("before", m_before),
		   cereal::make_nvp("after", m_after));
	}

private:
	int m_before = 0;
	int m_after = 0;
};

/**
 * @brief Scene-membership toggle: add (or re-add) / delete a batch of objects.
 *
 * Stores the target UIDs plus an `add` flag. Apply() re-dispatches the
 * originating membership events, so replay runs the same controller handler as a
 * live edit (its Submit is muted by the replay guard). Inverse() flips the flag;
 * the delete direction is batched, so delete-of-N records ONE op, not N.
 *
 * The pooled resources are NEVER removed: delete only drops the scene
 * references, so the inverse re-registers without any reload from disk.
 */
class SceneObjectAddOp : public Operation
{
public:
	SceneObjectAddOp() = default;

	/**
	 * @brief Constructs a membership toggle over a batch of objects.
	 * @param uids Target object UIDs (pooled resources).
	 * @param add true = add/re-add all; false = remove all scene references.
	 */
	SceneObjectAddOp(std::vector<int> uids, bool add)
		: m_uids(std::move(uids))
		, m_add(add)
	{}

	void Apply(OperationContext& ctx) override
	{
		if (m_add)
		{
			for (int uid : m_uids)
				ctx.events.Emit(editor::event::SceneObjectAddRequested{ uid });
		}
		else
		{
			ctx.events.Emit(editor::event::SceneObjectDeleteRequested{ m_uids });
		}
	}

	std::unique_ptr<Operation> Inverse() const override
	{
		return std::make_unique<SceneObjectAddOp>(m_uids, !m_add);
	}

	std::string Label() const override { return m_add ? "Add Object" : "Delete Object"; }

	/** @brief Serializes the target UID list + membership direction. */
	template<class Archive>
	void serialize(Archive& ar)
	{
		ar(cereal::make_nvp("uids", m_uids),
		   cereal::make_nvp("add", m_add));
	}

private:
	std::vector<int> m_uids;   ///< Target object UIDs (serialized).
	bool m_add = false;        ///< true = add/re-add; false = remove (inverse direction).
};

} // namespace neurus
