/**
 * @file TypeRegistration.cpp
 * @brief Cereal polymorphic type registration for scene objects.
 *
 * Registers all serializable scene types so derived types can be serialized
 * through base-class pointers. The macros generate template specializations at
 * global scope, so they must live in a .cpp file to avoid ODR violations.
 */

#include <cereal/archives/json.hpp>
#include <nlohmann/json.hpp>
#include <initializer_list>
#include <vector>
#include "asset/ResourceType.hpp"

#include "core/UID.hpp"
#include "scene/Camera.hpp"
#include "scene/DebugLine.hpp"
#include "scene/DebugMesh.hpp"
#include "scene/DebugPoints.hpp"
#include "scene/Environment.hpp"
#include "scene/Light.hpp"
#include "scene/Mesh.hpp"
#include "scene/ObjectID.hpp"
#include "scene/Sprite.hpp"

namespace {
using Json = nlohmann::ordered_json;

std::vector<int> ReferencedFields(const Json& data, std::initializer_list<const char*> fields)
{
	std::vector<int> references;
	for (const auto* field : fields)
		if (data.contains(field)) references.push_back(data.at(field).get<int>());
	return references;
}

std::vector<int> MeshReferences(const Json& data)
{
	return ReferencedFields(data, {"o_meshDataId", "o_shaderId"});
}

std::vector<int> DebugMeshReferences(const Json& data)
{
	return ReferencedFields(data, {"m_meshDataId"});
}

std::vector<int> EnvironmentReferences(const Json& data)
{
	return ReferencedFields(data, {"o_imageDataId"});
}
} // namespace

// --- Base type registration ---
NEURUS_REGISTER_RESOURCE_TYPE(UID, 0)
NEURUS_REGISTER_RESOURCE_TYPE(ObjectID, 0)

// --- Derived type registration ---
NEURUS_REGISTER_RESOURCE_TYPE(Camera, 1)
NEURUS_REGISTER_RESOURCE_TYPE(Mesh, 1, {}, {}, "m_name", MeshReferences)
NEURUS_REGISTER_RESOURCE_TYPE(Light, 1)
NEURUS_REGISTER_RESOURCE_TYPE(Sprite, 1)
NEURUS_REGISTER_RESOURCE_TYPE(DebugLine, 1)
NEURUS_REGISTER_RESOURCE_TYPE(DebugPoints, 1)
NEURUS_REGISTER_RESOURCE_TYPE(DebugMesh, 1, {}, {}, "m_name", DebugMeshReferences)
NEURUS_REGISTER_RESOURCE_TYPE(Environment, 1, {}, {}, "m_name", EnvironmentReferences)

// --- Polymorphic relations (UID base -> all pooled scene types) ---
// The pool stores shared_ptr<UID>, so every level of the hierarchy that can
// appear in it must be registered.
CEREAL_REGISTER_POLYMORPHIC_RELATION(neurus::UID, neurus::ObjectID)
CEREAL_REGISTER_POLYMORPHIC_RELATION(neurus::UID, neurus::Camera)
CEREAL_REGISTER_POLYMORPHIC_RELATION(neurus::UID, neurus::Mesh)
CEREAL_REGISTER_POLYMORPHIC_RELATION(neurus::UID, neurus::Light)
CEREAL_REGISTER_POLYMORPHIC_RELATION(neurus::UID, neurus::Sprite)
CEREAL_REGISTER_POLYMORPHIC_RELATION(neurus::UID, neurus::DebugLine)
CEREAL_REGISTER_POLYMORPHIC_RELATION(neurus::UID, neurus::DebugPoints)
CEREAL_REGISTER_POLYMORPHIC_RELATION(neurus::UID, neurus::DebugMesh)
CEREAL_REGISTER_POLYMORPHIC_RELATION(neurus::UID, neurus::Environment)

// --- Polymorphic relations (ObjectID base -> derived) ---
CEREAL_REGISTER_POLYMORPHIC_RELATION(neurus::ObjectID, neurus::Camera)
CEREAL_REGISTER_POLYMORPHIC_RELATION(neurus::ObjectID, neurus::Mesh)
CEREAL_REGISTER_POLYMORPHIC_RELATION(neurus::ObjectID, neurus::Light)
CEREAL_REGISTER_POLYMORPHIC_RELATION(neurus::ObjectID, neurus::Sprite)
CEREAL_REGISTER_POLYMORPHIC_RELATION(neurus::ObjectID, neurus::DebugLine)
CEREAL_REGISTER_POLYMORPHIC_RELATION(neurus::ObjectID, neurus::DebugPoints)
CEREAL_REGISTER_POLYMORPHIC_RELATION(neurus::ObjectID, neurus::DebugMesh)
CEREAL_REGISTER_POLYMORPHIC_RELATION(neurus::ObjectID, neurus::Environment)

CEREAL_REGISTER_DYNAMIC_INIT(neurus_scene_types)
