/**
 * @file DataBindings.cpp
 * @brief `neurus.data`: the pool-wide typed collections and their proxies.
 *
 * `neurus.data.cameras`, `.lights`, `.meshes` and `.environments` enumerate the
 * whole resource pool, so a pooled object detached from the scene (undo history)
 * stays reachable. Each collection is constructed once with the engine's
 * `ScriptView`; the proxies it hands out copy that view and resolve their own
 * object through the run's resource pool on every access, so nothing is cached
 * and no collection holds a run-scoped pointer. Names resolve through the pool's
 * per-type registry, which is authoritative for lookup. Collections are empty -
 * never a null dereference - when the run has no resource lookup. No setter
 * writes a C++ property: each resolves its target, then routes the exact typed
 * event through the run dispatch, which delivers it synchronously to the
 * controller that owns the write.
 */

#include <pybind11/pybind11.h>

#include <cstddef>
#include <memory>
#include <string>
#include <tuple>

#include "core/IResourceLookup.hpp"
#include "editor/events/SceneEvents.hpp"
#include "scene/Camera.hpp"
#include "scene/Environment.hpp"
#include "scene/Light.hpp"
#include "scene/Material.hpp"
#include "scene/Mesh.hpp"
#include "scene/ObjectID.hpp"
#include "scene/Scene.hpp"
#include "script/ScriptContext.hpp"
#include "script/bindings/Bindings.hpp"
#include "script/bindings/ShaderBindings.hpp"
#include "script/proxies/ObjectProxy.hpp"
#include "script/proxies/ProxyBase.hpp"
#include "script/proxies/SceneProxies.hpp"
#include "script/proxies/Transform3DProxy.hpp"

namespace py = pybind11;

namespace neurus
{
namespace script
{
namespace
{

/// Converts a scene vector to a Python 3-tuple.
py::tuple ToTuple(const glm::vec3& value)
{
	return py::make_tuple(value.x, value.y, value.z);
}

/// Expose mathematical rows, rather than GLM's column-major storage order.
py::tuple MatrixRows(const glm::mat4& value)
{
	py::tuple rows(4);
	for (int row = 0; row < 4; ++row)
		rows[row] = py::make_tuple(value[0][row], value[1][row], value[2][row], value[3][row]);
	return rows;
}

/// Compute the world AABB from the rendered vertices and the current model matrix.
py::object MeshBounds(const Mesh& mesh)
{
	if (!mesh.o_mesh || mesh.o_mesh->GetVertexCount() == 0)
		return py::none();
	const auto& vertices = mesh.o_mesh->GetMeshData().dataArray;
	const auto model = mesh.GetModelMatrix();
	glm::vec3 minimum(model * glm::vec4(vertices[0], vertices[1], vertices[2], 1.0f));
	glm::vec3 maximum = minimum;
	for (std::size_t i = 14; i + 2 < vertices.size(); i += 14)
	{
		const glm::vec3 position(model * glm::vec4(vertices[i], vertices[i + 1], vertices[i + 2], 1.0f));
		minimum = glm::min(minimum, position);
		maximum = glm::max(maximum, position);
	}
	return py::make_tuple(ToTuple(minimum), ToTuple(maximum));
}

/**
 * @brief Stateless typed collection over the run's whole resource pool.
 *
 * Iteration and lookups go through `ScriptContext::resources`, not the scene, so
 * a pooled object detached from the scene (undo history) is still reachable. A
 * name resolves through the pool's per-type registry, which is authoritative for
 * lookup; a proxy's display `name` still reads `ObjectID::o_name`. Empty - never
 * a null dereference - when the run has no resource lookup.
 *
 * @tparam Proxy Typed proxy handed out for each pooled object.
 * @tparam T Pooled type to enumerate and look up (Mesh, Camera, ...).
 */
template <typename Proxy, typename T>
struct ResourceCollection
{
	const ScriptView* view = nullptr;

	/// @brief The run's resource pool, or nullptr when the run has no document.
	const IResourceLookup* Pool() const
	{
		return PoolOf(view);
	}

	/// @brief Snapshot of every pooled object of type @p T as a proxy list.
	py::list Snapshot() const
	{
		py::list result;
		const IResourceLookup* pool = Pool();
		if (pool == nullptr)
		{
			return result;
		}
		pool->ForEach<T>([this, &result](const std::shared_ptr<T>& obj)
		{
			result.append(py::cast(Proxy{obj->GetObjectID(), view}));
		});
		return result;
	}

	/// @brief Number of pooled objects of type @p T.
	py::ssize_t Count() const
	{
		py::ssize_t count = 0;
		const IResourceLookup* pool = Pool();
		if (pool != nullptr)
		{
			pool->ForEach<T>([&count](const std::shared_ptr<T>&) { ++count; });
		}
		return count;
	}

	/// @brief Proxy for a pooled UID, or None when absent or of another type.
	py::object Lookup(int uid) const
	{
		const IResourceLookup* pool = Pool();
		if (pool == nullptr || pool->Get<T>(uid) == nullptr)
		{
			return py::none();
		}
		return py::cast(Proxy{uid, view});
	}

	/// @brief True when a pooled object of type @p T has this UID.
	bool Contains(int uid) const
	{
		const IResourceLookup* pool = Pool();
		return pool != nullptr && pool->Get<T>(uid) != nullptr;
	}

	/// @brief Proxy for a registered name, or None when the name is absent.
	py::object LookupName(const std::string& name) const
	{
		const IResourceLookup* pool = Pool();
		if (pool == nullptr)
		{
			return py::none();
		}
		const std::shared_ptr<T> obj = pool->GetByName<T>(name);
		if (!obj)
		{
			return py::none();
		}
		return py::cast(Proxy{obj->GetObjectID(), view});
	}
};

template <typename Proxy, typename T>
void RegisterResourceCollection(py::module_& data, const char* name)
{
	using Collection = ResourceCollection<Proxy, T>;
	py::class_<Collection>(data, (std::string("_") + name).c_str())
		.def("__iter__", [](const Collection& s) { return py::iter(s.Snapshot()); })
		.def("__len__", [](const Collection& s) { return s.Count(); })
		.def("__getitem__", [](const Collection& s, int uid) -> py::object { return s.Lookup(uid); })
		.def("__contains__", [](const Collection& s, int uid) { return s.Contains(uid); },
		     "True when a pooled object of this type has the given UID.")
		.def("__getitem__",
		     [](const Collection& s, const std::string& key) -> py::object { return s.LookupName(key); })
		.def("__contains__",
		     [](const Collection& s, const std::string& name) { return !s.LookupName(name).is_none(); },
		     "True when a registered name resolves to a pooled object of this type.");
}

}  // namespace

/// @brief Registers the typed proxy and pool collection classes (once).
void RegisterDataBindings(py::module_& data)
{
	py::class_<CameraProxy, ObjectProxy, Transform3DProxy>(data, "Camera", "Proxy over a scene camera.")
		.def_property(
			"fov",
			[](const CameraProxy& s) { return s.Resolve()->cam_pers; },
			[](const CameraProxy& s, float value)
			{
				s.Resolve();
				EmitEvent(s, editor::intent::SetCameraFov{s.uid, value});
			})
		.def_property_readonly("near", [](const CameraProxy& s) { return s.Resolve()->cam_near; })
		.def_property_readonly("far", [](const CameraProxy& s) { return s.Resolve()->cam_far; })
		.def_property_readonly("target", [](const CameraProxy& s) { return ToTuple(s.Resolve()->cam_tar); },
		     "World-space look-at target.")
		.def_property_readonly("up", [](const CameraProxy& s)
		     {
			     const auto view = s.Resolve()->GetViewMatrix();
			     return ToTuple(glm::vec3(view[0][1], view[1][1], view[2][1]));
		     }, "Camera's orthonormal up direction in world space, derived from its look-at view.")
		.def_property_readonly("view",
		     [](const CameraProxy& s) { return MatrixRows(s.Resolve()->GetViewMatrix()); },
		     "World-to-view matrix as four rows; multiply by a column vector.")
		.def_property_readonly("projection",
		     [](const CameraProxy& s) { return MatrixRows(s.Resolve()->GetProjectionMatrix()); },
		     "View-to-clip matrix as four rows, including the Vulkan Y flip.")
		.def_property_readonly("aspect", [](const CameraProxy& s)
		     {
			     const auto* camera = s.Resolve();
			     return camera->cam_w / camera->cam_h;
		     }, "Current camera viewport width divided by height.")
		.def_property(
			"position",
			[](const CameraProxy& s) { return ToTuple(s.Resolve()->GetPosition()); },
			[](const CameraProxy& s, std::tuple<float, float, float> value)
			{
				const Camera* cam = s.Resolve();
				const auto [x, y, z] = value;
				EmitEvent(s, editor::intent::SetCameraPose{s.uid, x, y, z,
				                              cam->cam_tar.x, cam->cam_tar.y, cam->cam_tar.z});
			})
		.def_property_readonly("rotation",
		     [](const CameraProxy& s) { return ToTuple(s.Resolve()->GetRotation()); })
		.def_property(
			"is_active",
			[](const CameraProxy& s)
			{
				const Scene* scene = (s.view != nullptr && s.view->ctx != nullptr) ? s.view->ctx->scene : nullptr;
				return scene != nullptr && scene->ActiveCameraID() == s.uid;
			},
			// Activation names no object: it sets the scene's active camera, so
			// there is no target to resolve first.
			[](const CameraProxy& s, bool value) { EmitEvent(s, editor::intent::SetActiveCamera{value ? s.uid : 0}); });

	py::class_<LightProxy, ObjectProxy, Transform3DProxy>(data, "Light", "Proxy over a scene light.")
		.def_property_readonly("type",
		     [](const LightProxy& s) { return static_cast<int>(s.Resolve()->light_type); })
		.def_property(
			"power",
			[](const LightProxy& s) { return s.Resolve()->light_power; },
			[](const LightProxy& s, float value)
			{
				s.Resolve();
				EmitEvent(s, editor::intent::SetLightPower{s.uid, value});
			})
		.def_property(
			"color",
			[](const LightProxy& s) { return ToTuple(s.Resolve()->light_color); },
			[](const LightProxy& s, std::tuple<float, float, float> value)
			{
				s.Resolve();
				const auto [r, g, b] = value;
				EmitEvent(s, editor::intent::SetLightColor{s.uid, r, g, b});
			})
		.def_property(
			"radius",
			[](const LightProxy& s) { return s.Resolve()->light_radius; },
			[](const LightProxy& s, float value)
			{
				s.Resolve();
				EmitEvent(s, editor::intent::SetLightRadius{s.uid, value});
			})
		.def_property(
			"shadow",
			[](const LightProxy& s) { return s.Resolve()->use_shadow; },
			[](const LightProxy& s, bool value)
			{
				s.Resolve();
				EmitEvent(s, editor::intent::SetLightShadow{s.uid, value});
			})
		.def_property(
			"cutoff",
			[](const LightProxy& s) { return s.Resolve()->spot_cutoff; },
			[](const LightProxy& s, float value)
			{
				s.Resolve();
				EmitEvent(s, editor::intent::SetLightCutoff{s.uid, value});
			})
		.def_property(
			"outer_cutoff",
			[](const LightProxy& s) { return s.Resolve()->spot_outer_cutoff; },
			[](const LightProxy& s, float value)
			{
				s.Resolve();
				EmitEvent(s, editor::intent::SetLightOuterCutoff{s.uid, value});
			});

	py::class_<MeshProxy, ObjectProxy, Transform3DProxy> meshClass(
		data, "Mesh", "Proxy over a scene mesh.");
	meshClass
		.def_property_readonly("mesh_path", [](const MeshProxy& s)
		     {
			     const auto* mesh = s.Resolve();
			     return mesh->o_mesh ? mesh->o_mesh->GetPath() : std::string{};
		     }, "Source OBJ path, or an empty string for missing or procedural geometry.")
		.def_property_readonly("bounds", [](const MeshProxy& s) { return MeshBounds(*s.Resolve()); },
		     "World-space AABB as (minimum_xyz, maximum_xyz), or None for empty geometry.")
		.def_property(
			"shadow",
			[](const MeshProxy& s) { return s.Resolve()->using_shadow; },
			[](const MeshProxy& s, bool value)
			{
				s.Resolve();
				EmitEvent(s, editor::intent::SetMeshShadow{s.uid, value});
			})
		.def_property(
			"using_material",
			[](const MeshProxy& s) { return s.Resolve()->using_material; },
			[](const MeshProxy& s, bool value)
			{
				s.Resolve();
				EmitEvent(s, editor::intent::SetMeshMaterial{s.uid, value});
			})
		.def_property_readonly("material",
		     [](const MeshProxy& s) -> py::object
		     {
			     const std::shared_ptr<Material>& mat = s.Resolve()->o_material;
			     if (!mat)
			     {
				     return py::none();
			     }
			     return py::str(mat->mat_name);
		     });
	RegisterMeshShaderBindings(meshClass);

	py::class_<EnvironmentProxy, ObjectProxy, Transform3DProxy>(data, "Environment", "Proxy over the scene environment.")
		.def_property(
			"intensity",
			[](const EnvironmentProxy& s) { return s.Resolve()->GetIntensity(); },
			[](const EnvironmentProxy& s, float value)
			{
				s.Resolve();
				EmitEvent(s, editor::intent::SetEnvironmentIntensity{s.uid, value});
			})
		.def_property(
			"rotation",
			[](const EnvironmentProxy& s) { return s.Resolve()->GetRotation(); },
			[](const EnvironmentProxy& s, float value)
			{
				s.Resolve();
				EmitEvent(s, editor::intent::SetEnvironmentRotation{s.uid, value});
			});

	RegisterResourceCollection<CameraProxy, Camera>(data, "cameras");
	RegisterResourceCollection<LightProxy, Light>(data, "lights");
	RegisterResourceCollection<MeshProxy, Mesh>(data, "meshes");
	RegisterResourceCollection<EnvironmentProxy, Environment>(data, "environments");
}

/// @brief Installs the pool-wide collections as `neurus.data` attributes.
void InstallDataViews(py::module_& data, const ScriptView* view)
{
	data.attr("cameras") = py::cast(ResourceCollection<CameraProxy, Camera>{view});
	data.attr("lights") = py::cast(ResourceCollection<LightProxy, Light>{view});
	data.attr("meshes") = py::cast(ResourceCollection<MeshProxy, Mesh>{view});
	data.attr("environments") = py::cast(ResourceCollection<EnvironmentProxy, Environment>{view});
}

}  // namespace script
}  // namespace neurus
