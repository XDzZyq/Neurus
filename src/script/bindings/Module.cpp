/**
 * @file Module.cpp
 * @brief Registration of the embedded `neurus` module and its link anchor.
 *
 * `PYBIND11_EMBEDDED_MODULE` installs a static registrar that calls
 * `PyImport_AppendInittab`; pybind11 fails the registration when the
 * interpreter is already running, so it must run before `Py_Initialize*`.
 * A static initializer in a static library is dropped together with its
 * translation unit, so `ScriptEngine::Impl::Init` references
 * `ForceLinkBindings()` to keep this unit in the link.
 *
 * The module is split by subject, not by layer: `neurus.data` is the resource
 * pool (and `neurus.data.scene` is the same module object as
 * `neurus.scene`), `neurus.scene` is the scene being edited, and
 * `neurus.render` holds the render settings. Classes are registered once. The
 * view instances are created once per interpreter by `InstallNeurusViews()`,
 * which receives the engine's `ScriptView` - there is no process-wide
 * current-view pointer.
 */

#include <pybind11/embed.h>

#include "script/ScriptView.hpp"
#include "script/bindings/Bindings.hpp"

namespace py = pybind11;

namespace neurus
{
namespace script
{

void ForceLinkBindings()
{
	// Intentionally empty: existing is the point. Referencing this symbol from
	// the engine forces the linker to keep this translation unit - and with it
	// the static embedded-module registrar below - in the binary.
}

void RegisterNeurusModule(py::module_& m)
{
	m.doc() = "Neurus scripting API.";

	py::module_ data = m.def_submodule("data", "Resource pool access.");
	py::module_ scene = m.def_submodule("scene", "Current scene access.");
	py::module_ render = m.def_submodule("render", "Render settings.");
	py::module_ shader = m.def_submodule("shader", "Shader assets and units.");
	py::module_ assets = m.def_submodule("assets", "Project exports and installed assets.");

	// Shader classes first: DataBindings adds the Mesh.shader slot, which
	// returns a registered ShaderSlot class.
	RegisterShaderBindings(shader);
	RegisterObjectBindings(data);
	RegisterDataBindings(data);
	RegisterSceneBindings(scene);
	RegisterConfigBindings(render);
	RegisterGraphBindings(render);

	// `neurus.data.scene` is the scene module itself, not a second proxy object.
	data.attr("scene") = scene;
}

void InstallNeurusViews(py::module_& m, const ScriptView* view)
{
	py::module_ data = m.attr("data");
	py::module_ scene = m.attr("scene");
	py::module_ render = m.attr("render");
	py::module_ shader = m.attr("shader");
	py::module_ assets = m.attr("assets");
	InstallObjectViews(data, view);
	InstallDataViews(data, view);
	InstallSceneViews(scene, view);
	InstallConfigProxies(render, view);
	InstallGraphProxy(render, view);
	InstallShaderViews(shader, data, view);
	InstallAssetBindings(assets, view);
}

}  // namespace script
}  // namespace neurus

PYBIND11_EMBEDDED_MODULE(neurus, m)
{
	neurus::script::RegisterNeurusModule(m);
}
