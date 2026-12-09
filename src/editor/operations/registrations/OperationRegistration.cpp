/**
 * @file OperationRegistration.cpp
 * @brief Cereal polymorphic type registration for undoable operations.
 *
 * Registers every concrete Operation subclass so the undo/redo stacks round-trip
 * through a project file. These macros generate template specializations at
 * global scope, so they MUST reside in a .cpp file; the abstract Operation base
 * is NOT registered, only concrete leaf types.
 */

#include <cereal/archives/json.hpp>
#include <cereal/types/polymorphic.hpp>

#include "editor/operations/ConfigOperations.hpp"
#include "editor/operations/GraphOperations.hpp"
#include "editor/operations/GraphTopologyOperations.hpp"
#include "editor/operations/PassShaderStageOperation.hpp"
#include "editor/operations/Operation.hpp"
#include "editor/operations/SceneOperations.hpp"
#include "editor/operations/ScriptOperations.hpp"
#include "editor/operations/ShaderOperations.hpp"
#include "editor/operations/ShaderEditOperations.hpp"

// --- Concrete type registration (stable, stringized token names) ---
CEREAL_REGISTER_TYPE(neurus::SetLightPowerOp)
CEREAL_REGISTER_TYPE(neurus::SetLightColorOp)
CEREAL_REGISTER_TYPE(neurus::SetLightShadowOp)
CEREAL_REGISTER_TYPE(neurus::SetPositionOp)
CEREAL_REGISTER_TYPE(neurus::SetRotationOp)
CEREAL_REGISTER_TYPE(neurus::SetScaleOp)
CEREAL_REGISTER_TYPE(neurus::SetNameOp)
CEREAL_REGISTER_TYPE(neurus::SetVisibilityOp)
CEREAL_REGISTER_TYPE(neurus::SetLightRadiusOp)
CEREAL_REGISTER_TYPE(neurus::SetLightCutoffOp)
CEREAL_REGISTER_TYPE(neurus::SetLightOuterCutoffOp)
CEREAL_REGISTER_TYPE(neurus::SetLightRatioOp)
CEREAL_REGISTER_TYPE(neurus::SetMeshShadowOp)
CEREAL_REGISTER_TYPE(neurus::SetMeshMaterialOp)
CEREAL_REGISTER_TYPE(neurus::SetEnvIntensityOp)
CEREAL_REGISTER_TYPE(neurus::SetEnvRotationOp)
CEREAL_REGISTER_TYPE(neurus::SetDebugColorOp)
CEREAL_REGISTER_TYPE(neurus::SetDebugOpacityOp)
CEREAL_REGISTER_TYPE(neurus::SetDebugXRayOp)
CEREAL_REGISTER_TYPE(neurus::SetDebugLineWidthOp)
CEREAL_REGISTER_TYPE(neurus::SetDebugStippleOp)
CEREAL_REGISTER_TYPE(neurus::SetDebugPointTypeOp)
CEREAL_REGISTER_TYPE(neurus::SetDebugPointScaleOp)
CEREAL_REGISTER_TYPE(neurus::SetDebugProjectionModeOp)
CEREAL_REGISTER_TYPE(neurus::SetDebugPositionsOp)
CEREAL_REGISTER_TYPE(neurus::CameraTransformOp)
CEREAL_REGISTER_TYPE(neurus::CameraZoomOp)
CEREAL_REGISTER_TYPE(neurus::CameraFovOp)
CEREAL_REGISTER_TYPE(neurus::SetSelectionOp)
CEREAL_REGISTER_TYPE(neurus::SetActiveCameraOp)
CEREAL_REGISTER_TYPE(neurus::SceneObjectAddOp)
CEREAL_REGISTER_TYPE(neurus::CompositeOp)
CEREAL_REGISTER_TYPE(neurus::NamedCompositeOp)
CEREAL_REGISTER_TYPE(neurus::ScriptRunOp)
CEREAL_REGISTER_TYPE(neurus::SetRenderConfigOp)
CEREAL_REGISTER_TYPE(neurus::CreateRenderGraphOp)
CEREAL_REGISTER_TYPE(neurus::GraphNodeOp)
CEREAL_REGISTER_TYPE(neurus::GraphSocketOp)
CEREAL_REGISTER_TYPE(neurus::RenameGraphNodeOp)
CEREAL_REGISTER_TYPE(neurus::SetGraphNodePositionOp)
CEREAL_REGISTER_TYPE(neurus::SetGraphNodeWidthOp)
CEREAL_REGISTER_TYPE(neurus::SetGraphAliasOp)
CEREAL_REGISTER_TYPE(neurus::GraphConnectionOp)
CEREAL_REGISTER_TYPE(neurus::SetGraphOutputTagOp)
CEREAL_REGISTER_TYPE(neurus::SetGraphShaderOp)
CEREAL_REGISTER_TYPE(neurus::SetPassShaderStageOp)
CEREAL_REGISTER_TYPE(neurus::SetShaderUnitCodeOp)
CEREAL_REGISTER_TYPE(neurus::SetShaderUnitStructOp)
CEREAL_REGISTER_TYPE(neurus::ShaderReplaceOp)
CEREAL_REGISTER_TYPE(neurus::ShaderLinkOp)

// --- Polymorphic relations (Operation base -> concrete derived) ---
CEREAL_REGISTER_POLYMORPHIC_RELATION(neurus::Operation, neurus::SetLightPowerOp)
CEREAL_REGISTER_POLYMORPHIC_RELATION(neurus::Operation, neurus::SetLightColorOp)
CEREAL_REGISTER_POLYMORPHIC_RELATION(neurus::Operation, neurus::SetLightShadowOp)
CEREAL_REGISTER_POLYMORPHIC_RELATION(neurus::Operation, neurus::SetPositionOp)
CEREAL_REGISTER_POLYMORPHIC_RELATION(neurus::Operation, neurus::SetRotationOp)
CEREAL_REGISTER_POLYMORPHIC_RELATION(neurus::Operation, neurus::SetScaleOp)
CEREAL_REGISTER_POLYMORPHIC_RELATION(neurus::Operation, neurus::SetNameOp)
CEREAL_REGISTER_POLYMORPHIC_RELATION(neurus::Operation, neurus::SetVisibilityOp)
CEREAL_REGISTER_POLYMORPHIC_RELATION(neurus::Operation, neurus::SetLightRadiusOp)
CEREAL_REGISTER_POLYMORPHIC_RELATION(neurus::Operation, neurus::SetLightCutoffOp)
CEREAL_REGISTER_POLYMORPHIC_RELATION(neurus::Operation, neurus::SetLightOuterCutoffOp)
CEREAL_REGISTER_POLYMORPHIC_RELATION(neurus::Operation, neurus::SetLightRatioOp)
CEREAL_REGISTER_POLYMORPHIC_RELATION(neurus::Operation, neurus::SetMeshShadowOp)
CEREAL_REGISTER_POLYMORPHIC_RELATION(neurus::Operation, neurus::SetMeshMaterialOp)
CEREAL_REGISTER_POLYMORPHIC_RELATION(neurus::Operation, neurus::SetEnvIntensityOp)
CEREAL_REGISTER_POLYMORPHIC_RELATION(neurus::Operation, neurus::SetEnvRotationOp)
CEREAL_REGISTER_POLYMORPHIC_RELATION(neurus::Operation, neurus::SetDebugColorOp)
CEREAL_REGISTER_POLYMORPHIC_RELATION(neurus::Operation, neurus::SetDebugOpacityOp)
CEREAL_REGISTER_POLYMORPHIC_RELATION(neurus::Operation, neurus::SetDebugXRayOp)
CEREAL_REGISTER_POLYMORPHIC_RELATION(neurus::Operation, neurus::SetDebugLineWidthOp)
CEREAL_REGISTER_POLYMORPHIC_RELATION(neurus::Operation, neurus::SetDebugStippleOp)
CEREAL_REGISTER_POLYMORPHIC_RELATION(neurus::Operation, neurus::SetDebugPointTypeOp)
CEREAL_REGISTER_POLYMORPHIC_RELATION(neurus::Operation, neurus::SetDebugPointScaleOp)
CEREAL_REGISTER_POLYMORPHIC_RELATION(neurus::Operation, neurus::SetDebugProjectionModeOp)
CEREAL_REGISTER_POLYMORPHIC_RELATION(neurus::Operation, neurus::SetDebugPositionsOp)
CEREAL_REGISTER_POLYMORPHIC_RELATION(neurus::Operation, neurus::CameraTransformOp)
CEREAL_REGISTER_POLYMORPHIC_RELATION(neurus::Operation, neurus::CameraZoomOp)
CEREAL_REGISTER_POLYMORPHIC_RELATION(neurus::Operation, neurus::CameraFovOp)
CEREAL_REGISTER_POLYMORPHIC_RELATION(neurus::Operation, neurus::SetSelectionOp)
CEREAL_REGISTER_POLYMORPHIC_RELATION(neurus::Operation, neurus::SetActiveCameraOp)
CEREAL_REGISTER_POLYMORPHIC_RELATION(neurus::Operation, neurus::SceneObjectAddOp)
CEREAL_REGISTER_POLYMORPHIC_RELATION(neurus::Operation, neurus::CompositeOp)
CEREAL_REGISTER_POLYMORPHIC_RELATION(neurus::Operation, neurus::NamedCompositeOp)
CEREAL_REGISTER_POLYMORPHIC_RELATION(neurus::Operation, neurus::ScriptRunOp)
CEREAL_REGISTER_POLYMORPHIC_RELATION(neurus::Operation, neurus::SetRenderConfigOp)
CEREAL_REGISTER_POLYMORPHIC_RELATION(neurus::Operation, neurus::CreateRenderGraphOp)
CEREAL_REGISTER_POLYMORPHIC_RELATION(neurus::Operation, neurus::GraphNodeOp)
CEREAL_REGISTER_POLYMORPHIC_RELATION(neurus::Operation, neurus::GraphSocketOp)
CEREAL_REGISTER_POLYMORPHIC_RELATION(neurus::Operation, neurus::RenameGraphNodeOp)
CEREAL_REGISTER_POLYMORPHIC_RELATION(neurus::Operation, neurus::SetGraphNodePositionOp)
CEREAL_REGISTER_POLYMORPHIC_RELATION(neurus::Operation, neurus::SetGraphNodeWidthOp)
CEREAL_REGISTER_POLYMORPHIC_RELATION(neurus::Operation, neurus::SetGraphAliasOp)
CEREAL_REGISTER_POLYMORPHIC_RELATION(neurus::Operation, neurus::GraphConnectionOp)
CEREAL_REGISTER_POLYMORPHIC_RELATION(neurus::Operation, neurus::SetGraphOutputTagOp)
CEREAL_REGISTER_POLYMORPHIC_RELATION(neurus::Operation, neurus::SetGraphShaderOp)
CEREAL_REGISTER_POLYMORPHIC_RELATION(neurus::Operation, neurus::SetPassShaderStageOp)
CEREAL_REGISTER_POLYMORPHIC_RELATION(neurus::Operation, neurus::SetShaderUnitCodeOp)
CEREAL_REGISTER_POLYMORPHIC_RELATION(neurus::Operation, neurus::SetShaderUnitStructOp)
CEREAL_REGISTER_POLYMORPHIC_RELATION(neurus::Operation, neurus::ShaderReplaceOp)
CEREAL_REGISTER_POLYMORPHIC_RELATION(neurus::Operation, neurus::ShaderLinkOp)

// Forces this TU's registration to link when built into a static library.
// Serialization sites include OperationRegistration.hpp (CEREAL_FORCE_DYNAMIC_INIT)
// to odr-use this symbol so the registrations above are never dead-stripped.
CEREAL_REGISTER_DYNAMIC_INIT(neurus_operations)

CEREAL_REGISTER_TYPE(neurus::SetShaderCodeOp)
CEREAL_REGISTER_POLYMORPHIC_RELATION(neurus::Operation, neurus::SetShaderCodeOp)
CEREAL_REGISTER_TYPE(neurus::SetShaderGraphPresenceOp)
CEREAL_REGISTER_POLYMORPHIC_RELATION(neurus::Operation, neurus::SetShaderGraphPresenceOp)
CEREAL_REGISTER_TYPE(neurus::ShaderGraphNodeOp)
CEREAL_REGISTER_POLYMORPHIC_RELATION(neurus::Operation, neurus::ShaderGraphNodeOp)
CEREAL_REGISTER_TYPE(neurus::SetShaderGraphNodePositionOp)
CEREAL_REGISTER_POLYMORPHIC_RELATION(neurus::Operation, neurus::SetShaderGraphNodePositionOp)
CEREAL_REGISTER_TYPE(neurus::SetShaderGraphNodeWidthOp)
CEREAL_REGISTER_POLYMORPHIC_RELATION(neurus::Operation, neurus::SetShaderGraphNodeWidthOp)
CEREAL_REGISTER_TYPE(neurus::ShaderGraphConnectionOp)
CEREAL_REGISTER_POLYMORPHIC_RELATION(neurus::Operation, neurus::ShaderGraphConnectionOp)
CEREAL_REGISTER_TYPE(neurus::ShaderGraphRegionOp)
CEREAL_REGISTER_POLYMORPHIC_RELATION(neurus::Operation, neurus::ShaderGraphRegionOp)
CEREAL_REGISTER_TYPE(neurus::ShaderGraphLoopOp)
CEREAL_REGISTER_POLYMORPHIC_RELATION(neurus::Operation, neurus::ShaderGraphLoopOp)
CEREAL_REGISTER_TYPE(neurus::ShaderGraphLoopSlotOp)
CEREAL_REGISTER_POLYMORPHIC_RELATION(neurus::Operation, neurus::ShaderGraphLoopSlotOp)
CEREAL_REGISTER_TYPE(neurus::SetShaderFieldOp)
CEREAL_REGISTER_POLYMORPHIC_RELATION(neurus::Operation, neurus::SetShaderFieldOp)
CEREAL_REGISTER_TYPE(neurus::InsertShaderElementOp)
CEREAL_REGISTER_POLYMORPHIC_RELATION(neurus::Operation, neurus::InsertShaderElementOp)
