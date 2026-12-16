/**
 * @file SceneEvents.hpp
 * @brief Public scene edit intents and internal scene coordination events.
 *
 * editor::intent names actions to apply; history may reuse those same contracts.
 * editor::event names internal work requests, including selection restoration.
 *
 * Events are ephemeral value structs that carry plain INTEGER ids instead of
 * pointers: a UID stays a stable identity that controllers resolve against the
 * current scene at dispatch time. Each event carries `objectUid`; the scene
 * itself is never carried, so a scene swap can never leave a stale pointer.
 *
 * The one pointer exception is the content-creation reply slot
 * (`ObjectCreateResult*`): it is non-owning, borrowed from the emitter and valid
 * only during the synchronous dispatch, so it cannot outlive the event.
 */

#pragma once

#include <string>
#include <vector>

namespace neurus {

namespace editor::intent {

// ---------------------------------------------------------------------------
// Selection
// ---------------------------------------------------------------------------

/** @brief Requests scene-object selection (outliner click / viewport pick). */
struct SelectObject
{
	int objectUid = 0; ///< Selected object UID (0 = background click).
	int modifiers = 0; ///< Input::Modifiers bitmask.
};

/** @brief Requests deselection of a scene object. */
struct DeselectObject
{
	int objectUid = 0; ///< Object UID to deselect.
};

} // namespace editor::intent

namespace editor::event {

/**
 * @brief Absolute selection-set state applied to the scene.
 *
 * Emitted only when replaying a SetSelectionOp: live selection events mutate
 * the set incrementally, so the undoable operation stores the absolute list and
 * dispatches this to restore it at once.
 */
struct SelectionRestoreRequested
{
	std::vector<int> selectedUids; ///< Ordered selected object UIDs.
	int activeUid = 0;             ///< Active object UID (0 = none).
	int graphUid = 0;
	std::vector<int> selectedNodeUids;
	int activeNodeUid = 0;
};

/// UID-addressed absolute selection for graph topology transactions.
struct GraphSelectionRestoreRequested
{
	std::vector<int> selectedUids;
	int activeUid = 0;
	int graphUid = 0;
	std::vector<int> selectedNodeUids;
	int activeNodeUid = 0;
};

} // namespace editor::event

namespace editor::intent {

// ---------------------------------------------------------------------------
// Visibility
// ---------------------------------------------------------------------------

/** @brief Sets an object's viewport and render visibility. */
struct SetVisibility
{
	int objectUid = 0; ///< Object UID.
	bool viewportVisible = true; ///< Viewport (editor) visibility.
	bool renderVisible = true;   ///< Render (pipeline) visibility.
};

// ---------------------------------------------------------------------------
// Transform (Property Panel)
// ---------------------------------------------------------------------------

/** @brief Sets an object's absolute position. */
struct SetPosition
{
	int objectUid = 0;
	float posX = 0.0f;
	float posY = 0.0f;
	float posZ = 0.0f;
};

/** @brief Sets an object's absolute rotation (degrees, Z-up Euler). */
struct SetRotation
{
	int objectUid = 0;
	float rotX = 0.0f;
	float rotY = 0.0f;
	float rotZ = 0.0f;
};

/** @brief Sets an object's absolute scale. */
struct SetScale
{
	int objectUid = 0;
	float sclX = 1.0f;
	float sclY = 1.0f;
	float sclZ = 1.0f;
};

/** @brief Sets an object's display name. */
struct RenameObject
{
	int objectUid = 0;
	std::string name;
};

// ---------------------------------------------------------------------------
// Camera property events
// ---------------------------------------------------------------------------

struct SetCameraTarget
{
	int objectUid = 0;
	float targetX = 0.0f;
	float targetY = 0.0f;
	float targetZ = 0.0f;
};

struct SetCameraFov
{
	int objectUid = 0;
	float fov = 60.0f;
};

/**
 * @brief Absolute camera pose (position + look-at target) set.
 *
 * Emitted by an absolute pose write - the replay of a CameraTransformOp, or a
 * live script setting `Camera.position`. Live navigation events carry relative
 * deltas and cannot be replayed, so the op stores absolute endpoints.
 */
struct SetCameraPose
{
	int objectUid = 0;
	float posX = 0.0f;
	float posY = 0.0f;
	float posZ = 0.0f;
	float tarX = 0.0f;
	float tarY = 0.0f;
	float tarZ = 0.0f;
};

/**
 * @brief Absolute camera-activation set: which scene camera the viewport uses.
 *
 * `camUid` 0 means "deactivate" - a legal state in which the viewport looks
 * through its own camera. Activation is independent of selection. One event for
 * both the live toggle and the replay of SetActiveCameraOp.
 */
struct SetActiveCamera
{
	int camUid = 0;
};

// ---------------------------------------------------------------------------
// Mesh property events
// ---------------------------------------------------------------------------

struct SetMeshShadow
{
	int objectUid = 0;
	bool enabled = true;
};

struct SetMeshMaterial
{
	int objectUid = 0;
	bool enabled = true;
};

// ---------------------------------------------------------------------------
// Mesh shader
// ---------------------------------------------------------------------------

/**
 * @brief Emitted when the Shader Editor asks for the default shader of a mesh.
 *
 * UI intent for create: the Editor resolves the default G-buffer pair, compiles
 * and pools a new RenderShader, then asks SceneController to link it.
 */
struct CreateDefaultMeshShader
{
	int objectUid = 0;  ///< Target mesh UID.
};

// ---------------------------------------------------------------------------
// Light property events
// ---------------------------------------------------------------------------

struct SetLightPower
{
	int objectUid = 0;
	float power = 10.0f;
};

struct SetLightColor
{
	int objectUid = 0;
	float r = 1.0f;
	float g = 1.0f;
	float b = 1.0f;
};

struct SetLightRadius
{
	int objectUid = 0;
	float radius = 0.05f;
};

struct SetLightShadow
{
	int objectUid = 0;
	bool enabled = true;
};

struct SetLightCutoff
{
	int objectUid = 0;
	float cutoff = 0.9f;
};

struct SetLightRatio
{
	int objectUid = 0;
	float ratio = 1.0f;
};

struct SetLightOuterCutoff
{
	int objectUid = 0;
	float outerCutoff = 0.8f;
};

// ---------------------------------------------------------------------------
// Environment property events
// ---------------------------------------------------------------------------

struct SetEnvironmentIntensity
{
	int objectUid = 0;
	float intensity = 1.0f;
};

struct SetEnvironmentRotation
{
	int objectUid = 0;
	float rotation = 0.0f;
};

// ---------------------------------------------------------------------------
// Debug object property events
// ---------------------------------------------------------------------------
//
// One set of events for all three debug types: the shared knobs - color,
// opacity, x-ray - are the same property on three unrelated pools, so the
// controller resolves the UID against whichever pool holds it. A debug property
// edit is only visible after the overlay is re-flattened, which the mutation
// notification arranges.

/** @brief Debug object tint. Carries alpha: debug colors are vec4. */
struct SetDebugColor
{
	int objectUid = 0;
	float r = 1.0f;
	float g = 1.0f;
	float b = 1.0f;
	float a = 1.0f;
};

struct SetDebugOpacity
{
	int objectUid = 0;
	float opacity = 1.0f;
};

/** @brief Draw the object through geometry (depth test off). */
struct SetDebugXRay
{
	int objectUid = 0;
	bool xray = false;
};

struct SetDebugLineWidth
{
	int objectUid = 0;
	float width = 1.0f;
};

struct SetDebugLineStipple
{
	int objectUid = 0;
	bool stipple = false;
};

/** @brief Point sprite shape, as the int value of DebugPoints::PointType. */
struct SetDebugPointType
{
	int objectUid = 0;
	int pointType = 0;
};

/** @brief Point size: pixels when the projection mode is screen-space, else world units. */
struct SetDebugPointScale
{
	int objectUid = 0;
	float scale = 8.0f;
};

/** @brief 0 = screen-space size, 1 = world-space size. */
struct SetDebugProjectionMode
{
	int objectUid = 0;
	int projectionMode = 0;
};

/**
 * @brief Absolute replacement of a debug object's position list.
 *
 * Covers editing a coordinate, adding a row and removing a row alike, so the
 * list is always sent whole. Flattened to xyz triples because this header stays
 * glm-free. The O(n) copy is fine for hand-authored debug lists.
 */
struct SetDebugPositions
{
	int objectUid = 0;
	std::vector<float> xyz; ///< 3 floats per position, in object space.
};

} // namespace editor::intent

namespace editor::event {

// ---------------------------------------------------------------------------
// Scene membership (Add / Delete)
// ---------------------------------------------------------------------------

/**
 * @brief Adds an object to the scene.
 *
 * Emitted after a resource is loaded into the pool AND on undo/redo replay, so
 * replay runs the same handler as a live edit. Carries the object UID; the
 * controller fetches the pooled object, registers it, selects it, and records
 * the composite operation.
 */
struct SceneObjectAddRequested
{
	int objectUid = 0; ///< Pooled object UID.
};

/**
 * @brief Removes a BATCH of objects' scene references.
 *
 * The SINGLE removal path: emitted by the delete gesture (one event carrying
 * all selected UIDs) AND on undo/redo replay. The handler removes exactly these
 * UIDs - no selection logic, no operation recording. The pooled resources are
 * never removed from the pool.
 */
struct SceneObjectDeleteRequested
{
	std::vector<int> uids; ///< Object UIDs to remove (one or more).
};

} // namespace editor::event

namespace editor::intent {

/**
 * @brief Command/script delete gesture for an explicit UID list (also the Delete key).
 *
 * FORWARD-ONLY: the recorded composite replays via editor::event::SceneObjectDeleteRequested.
 * The handler removes exactly the listed scene objects and records ONE composite
 * operation, so N deletions are a single undo entry. The Delete key reaches this
 * event through the Editor, which stamps it with the current selection's UIDs;
 * stale and duplicate UIDs are ignored, and an empty list is a no-op.
 */
struct DeleteObjects
{
	std::vector<int> uids; ///< Scene object UIDs to remove (duplicates ignored).
};

} // namespace editor::intent

// ---------------------------------------------------------------------------
// Content creation (script / command requests)
// ---------------------------------------------------------------------------
//
// A request event carries a non-owning reply slot the Editor fills before the
// synchronous dispatch returns. Creation itself lands as the usual
// editor::event::SceneObjectAddRequested, so undo is unchanged.

/** @brief Reply slot for a content-creation request; filled by the Editor. */
struct ObjectCreateResult
{
	int         uid = 0;  ///< New object UID; 0 on failure.
	std::string error;    ///< Reason on failure.
};

namespace editor::intent {

/**
 * @brief Loads a mesh file into the pool and adds it to the scene.
 *
 * @p result is non-owning and valid only during the synchronous dispatch; it may
 * be null, in which case the outcome is only logged.
 */
struct ImportMesh
{
	std::string         path;              ///< Mesh file path, absolute or relative.
	std::string         name;              ///< Display name; empty keeps the generated one.
	ObjectCreateResult* result = nullptr;  ///< Optional reply slot, borrowed.
};

/**
 * @brief Creates a camera and adds it to the scene.
 *
 * @p result is non-owning and valid only during the synchronous dispatch; it may
 * be null, in which case the outcome is only logged.
 */
struct AddCamera
{
	std::string         name;              ///< Display name; empty keeps the generated one.
	ObjectCreateResult* result = nullptr;  ///< Optional reply slot, borrowed.
};

/**
 * @brief Duplicates a pooled mesh or camera and adds the copy to the scene.
 *
 * @p result is non-owning and valid only during the synchronous dispatch; it may
 * be null, in which case the outcome is only logged.
 */
struct DuplicateObject
{
	int                 sourceUid = 0;     ///< Pooled source object UID.
	std::string         name;              ///< Display name; empty generates "<source> Copy".
	ObjectCreateResult* result = nullptr;  ///< Optional reply slot, borrowed.
};

} // namespace editor::intent

} // namespace neurus
