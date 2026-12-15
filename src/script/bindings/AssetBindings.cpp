#include <pybind11/pybind11.h>

#include <cstdint>
#include <stdexcept>
#include <string>
#include <utility>

#include "asset/ResourceType.hpp"
#include "editor/events/ExportEvents.hpp"
#include "script/bindings/Bindings.hpp"
#include "script/bindings/GraphBindings.hpp"
#include "script/proxies/ObjectProxy.hpp"
#include "script/proxies/ShaderProxies.hpp"

namespace py = pybind11;

namespace neurus::script {

namespace {

// Opaque resource identity: no mutable pool access and no borrowed resource
// pointer survives a run. The project epoch prevents reused UIDs from crossing
// a new/open boundary.
struct AssetHandle : ProxyBase
{
	std::string type;
	std::uint64_t projectEpoch = 0;

	void Check() const
	{
		if (!view || !view->ctx || !view->ctx->graphProvider ||
		    view->ctx->graphProvider().projectEpoch != projectEpoch)
			throw py::value_error("Asset handle belongs to a previous project");
		const auto* pool = view->ctx->resources;
		const auto object = pool ? pool->Get(uid) : nullptr;
		const auto* resource = object.get();
		const auto* registration = resource ? ResourceTypeRegistration::Find(typeid(*resource)) : nullptr;
		if (!registration || registration->name != type)
			throw py::value_error("Asset handle refers to a missing or changed resource");
	}
};

AssetHandle MakeAssetHandle(int uid, std::string type, const ScriptView* view)
{
	if (!view || !view->ctx || !view->ctx->graphProvider)
		throw std::runtime_error("No project is available for an asset handle");
	AssetHandle handle{{uid, view}, std::move(type), view->ctx->graphProvider().projectEpoch};
	handle.Check();
	return handle;
}

int ExportUid(py::handle resource, const ScriptView* view)
{
	if (py::isinstance<AssetHandle>(resource))
	{
		const auto& asset = py::cast<const AssetHandle&>(resource);
		if (asset.view != view)
			throw py::value_error("Asset handle belongs to another script view");
		asset.Check();
		return asset.uid;
	}
	if (auto uid = GraphExportUid(resource, view))
		return *uid;
	if (py::isinstance<ShaderProxy>(resource))
	{
		const auto& shader = py::cast<const ShaderProxy&>(resource);
		if (shader.view != view)
			throw py::value_error("Resource proxy belongs to another script view");
		shader.Resolve();
		return shader.uid;
	}
	if (py::isinstance<ObjectProxy>(resource))
	{
		const auto& object = py::cast<const ObjectProxy&>(resource);
		if (object.view != view)
			throw py::value_error("Resource proxy belongs to another script view");
		object.Resolve();
		return object.uid;
	}
	throw py::type_error("Expected an asset handle or pooled render graph, graph node, shader, or object proxy");
}

} // namespace

void InstallAssetBindings(py::module_& assets, const ScriptView* view)
{
	py::class_<AssetHandle>(assets, "AssetHandle")
		.def_property_readonly("uid", [](const AssetHandle& asset) { asset.Check(); return asset.uid; })
		.def_property_readonly("type", [](const AssetHandle& asset) { asset.Check(); return asset.type; });
	assets.def("mark_export", [view](py::object resource, const std::string& id) {
		const int uid = ExportUid(resource, view);
		EmitCheckedEvent(ProxyBase{uid, view}, editor::intent::MarkExport{uid, id});
	}, py::arg("resource"), py::arg("id"));
	assets.def("unmark_export", [view](const std::string& id) {
		EmitCheckedEvent(ProxyBase{0, view}, editor::intent::UnmarkExport{id});
	}, py::arg("id"));
	assets.def("retarget_export", [view](const std::string& id, py::object resource) {
		const int uid = ExportUid(resource, view);
		EmitCheckedEvent(ProxyBase{uid, view}, editor::intent::RetargetExport{id, uid});
	}, py::arg("id"), py::arg("resource"));
	assets.def("append_shader", [view](const std::string& qualifiedId) {
		int uid = 0;
		EmitCheckedEvent(ProxyBase{0, view}, editor::intent::AppendShaderExport{qualifiedId, 0, &uid});
		if (uid <= 0)
			throw std::runtime_error("No shader was appended");
		ShaderProxy shader(uid, view);
		shader.Resolve();
		return shader;
	}, py::arg("qualified_id"));
	assets.def("append", [view](const std::string& qualifiedId) {
		int uid = 0;
		std::string type;
		EmitCheckedEvent(ProxyBase{0, view}, editor::intent::AppendAsset{qualifiedId, 0, &uid, nullptr, &type});
		if (uid <= 0 || type.empty())
			throw std::runtime_error("No asset was appended");
		return MakeAssetHandle(uid, std::move(type), view);
	}, py::arg("qualified_id"));
	assets.def("reference", [view](const std::string& qualifiedId) -> py::object {
		int uid = 0;
		std::string type;
		EmitCheckedEvent(ProxyBase{0, view}, editor::intent::ReferenceAsset{qualifiedId, &uid, nullptr, {}, &type});
		if (uid <= 0 || type.empty())
			throw std::runtime_error("No asset was referenced");
		if (type == "neurus::RenderShader" || type == "neurus::ComputeShader")
		{
			ShaderProxy shader(uid, view);
			shader.Resolve();
			return py::cast(shader);
		}
		return py::cast(MakeAssetHandle(uid, std::move(type), view));
	}, py::arg("qualified_id"));
	assets.def("make_local", [view](py::object resource) {
		const int uid = ExportUid(resource, view);
		EmitCheckedEvent(ProxyBase{uid, view}, editor::intent::MakeLocal{uid});
		return resource;
	}, py::arg("resource"));
}

} // namespace neurus::script
