#include <pybind11/pybind11.h>
#include <pybind11/stl.h>

#include <map>
#include <memory>
#include <optional>
#include <string>

#include "asset/data/render_graph/CPUGraphValidation.hpp"
#include "asset/data/RenderGraphNodeData.hpp"
#include "asset/ResourceType.hpp"
#include "editor/events/GraphEvents.hpp"
#include "editor/events/ExportEvents.hpp"
#include "script/bindings/Bindings.hpp"
#include "script/proxies/ObjectProxy.hpp"
#include "script/proxies/ShaderProxies.hpp"

namespace py = pybind11;

namespace neurus::script {

namespace {

using CPUGraphNode = RenderGraphData::NodeType;

// Unpooled built-in nodes have no UID; generations guard their saved handles
// if a node is removed and its address and name are reused.
struct NodeGenerations
{
	std::size_t Get(const std::string& name, std::uint64_t project)
	{
		if (projectEpoch != project)
		{
			active.clear();
			projectEpoch = project;
		}
		auto [it, inserted] = active.try_emplace(name, next);
		if (inserted)
			++next;
		return it->second;
	}

	std::uint64_t projectEpoch = 0;
	std::size_t next = 0;
	std::map<std::string, std::size_t> active;
};

struct GraphProxy : ProxyBase
{
	std::shared_ptr<NodeGenerations> generations;

	ScriptGraphView Read() const
	{
		if (view && view->ctx && view->ctx->graphProvider)
			return view->ctx->graphProvider();
		return {};
	}

	const RenderGraphData& Topology() const
	{
		auto current = Read();
		if (!current.topology)
			throw std::runtime_error("No render graph is available");
		return *current.topology;
	}

	const CPUGraphNode& FindNode(const std::string& name) const
	{
		for (const auto& node : Topology().nodes)
			if (node->name == name)
				return *node;
		throw py::key_error("Unknown graph node '" + name + "'");
	}

	void RequireEditable() const
	{
		if (!Read().uid)
			throw py::value_error("Call neurus.render.graph.create() before editing the built-in graph");
	}
};

// Resolve every use against the current document. Its epoch changes on project
// new/open, including reopening files with the same pooled graph UID.
struct NodeProxy
{
	GraphProxy graph;
	std::string name;
	const CPUGraphNode* identity = nullptr;
	ScriptGraphView document;
	std::size_t generation;
	int uid = 0;

	NodeProxy(const GraphProxy& g, const CPUGraphNode* node)
		: graph(g), name(node ? node->name : ""), identity(node),
		  document(g.Read()), generation(g.generations->Get(name, document.projectEpoch)),
		  uid(node && document.topology ? document.topology->NodeUid(*node) : 0)
	{}

	void CheckDocument() const
	{
		const auto current = graph.Read();
		if (!current.topology || current.uid != document.uid || current.projectEpoch != document.projectEpoch)
			throw py::value_error("This graph handle belongs to a previous document");
	}

	const CPUGraphNode& Get() const
	{
		CheckDocument();
		const auto& topology = graph.Topology();
		if (uid > 0)
		{
			for (const auto& node : topology.nodes)
				if (topology.NodeUid(*node) == uid)
					return *node;
		}
		else
		{
			// The unmaterialized built-in graph has no pooled node UIDs.
			// Keep its handles guarded by their original projection identity.
			for (const auto& node : topology.nodes)
				if (node.get() == identity && node->name == name &&
				    topology.NodeUid(*node) == 0 &&
				    generation == graph.generations->Get(name, document.projectEpoch))
					return *node;
		}
		throw py::value_error("Stale graph node '" + name + "'");
	}
};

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
		const auto* registration = object ? ResourceTypeRegistration::Find(typeid(*object)) : nullptr;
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
	if (py::isinstance<GraphProxy>(resource))
	{
		const auto& graph = py::cast<const GraphProxy&>(resource);
		if (graph.view != view)
			throw py::value_error("Resource proxy belongs to another script view");
		const auto uid = graph.Read().uid;
		if (!uid)
			throw py::value_error("Built-in render graph is not a pooled resource; call create() first");
		const auto* pool = view && view->ctx ? view->ctx->resources : nullptr;
		if (!pool || !pool->Get<RenderGraphData>(*uid))
			throw std::runtime_error("Render graph proxy refers to a missing graph");
		return *uid;
	}
	if (py::isinstance<NodeProxy>(resource))
	{
		const auto& node = py::cast<const NodeProxy&>(resource);
		if (node.graph.view != view)
			throw py::value_error("Resource proxy belongs to another script view");
		node.Get(); // Reject stale handles before their UID can address another resource.
		if (node.uid <= 0)
			throw py::value_error("Built-in graph nodes are not pooled resources");
		const auto* pool = view && view->ctx ? view->ctx->resources : nullptr;
		if (!pool || !pool->Get<RenderGraphNodeData>(node.uid))
			throw std::runtime_error("Graph node proxy refers to a missing definition");
		return node.uid;
	}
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

enum class SocketKind { Input, Output, SceneOutput };

struct SocketProxy
{
	NodeProxy owner;
	std::string name;
	SocketKind kind;

	const CPUPort* Port() const
	{
		owner.CheckDocument();
		if (kind == SocketKind::SceneOutput)
			return nullptr;
		const CPUGraphNode& node = owner.Get();
		if (kind == SocketKind::Output)
		{
			for (const auto& socket : node.outputs)
				if (socket->name == name)
					return &socket->data;
		}
		else
		{
			for (const auto& socket : node.inputs)
				if (socket->name == name)
					return &socket->data;
		}
		throw py::key_error("Stale socket '" + node.name + "." + name + "'");
	}

	GraphEndpoint Endpoint() const
	{
		Port();
		return {kind == SocketKind::SceneOutput ? std::string{} : owner.Get().name, name};
	}

	std::optional<SocketProxy> Source() const
	{
		Port();
		if (kind == SocketKind::SceneOutput)
		{
			const auto& outputs = owner.graph.Topology().sceneOutputs;
			auto found = outputs.find(name);
			if (found != outputs.end())
			{
				const auto& endpoint = found->second;
				return SocketProxy{NodeProxy(owner.graph, &owner.graph.FindNode(endpoint.node)),
				                   endpoint.port, SocketKind::Output};
			}
		}
		else if (kind == SocketKind::Input)
		{
			for (const auto& input : owner.Get().inputs)
			{
				if (input->name == name && input->IsConnected())
					return SocketProxy{NodeProxy(owner.graph, input->incoming.from->owner),
					                   input->incoming.from->name, SocketKind::Output};
			}
		}
		return std::nullopt;
	}

	void SetTag(const GraphOutputTag& tag) const
	{
		owner.graph.RequireEditable();
		if (kind != SocketKind::Output)
			throw py::value_error("Resource tags belong to pass output sockets");
		EmitCheckedEvent(owner.graph, editor::intent::SetRenderGraphTag{Endpoint(), tag});
	}
};

struct Edge
{
	std::string fromNode;
	std::string fromPort;
	std::string toNode;
	std::string toPort;
};

template<typename SocketList>
py::dict NodeSockets(const NodeProxy& node, const SocketList& sockets, SocketKind kind)
{
	py::dict result;
	for (const auto& socket : sockets)
		result[py::str(socket->name)] = py::cast(SocketProxy{node, socket->name, kind});
	return result;
}

void RegisterTags(py::module_& render)
{
	py::enum_<GraphFormat>(render, "GraphFormat")
		.value("none", GraphFormat::None).value("rgba16f", GraphFormat::Rgba16f)
		.value("rgba8_srgb", GraphFormat::Rgba8Srgb).value("rgba8_unorm", GraphFormat::Rgba8Unorm)
		.value("r8_unorm", GraphFormat::R8Unorm).value("r32_uint", GraphFormat::R32Uint)
		.value("d32_sfloat", GraphFormat::D32Sfloat).value("r32_sfloat", GraphFormat::R32Sfloat);
	py::enum_<GraphUsage>(render, "GraphUsage")
		.value("logical", GraphUsage::Logical).value("color_sampled", GraphUsage::ColorSampled)
		.value("storage_sampled", GraphUsage::StorageSampled).value("depth_sampled", GraphUsage::DepthSampled);
	py::enum_<GraphExtent>(render, "GraphExtent")
		.value("render", GraphExtent::Render).value("shadow", GraphExtent::Shadow);
	py::enum_<GraphLayers>(render, "GraphLayers")
		.value("single", GraphLayers::Single).value("lights", GraphLayers::Lights);
	py::class_<GraphOutputTag>(render, "OutputTag")
		.def(py::init<GraphFormat, GraphUsage, GraphExtent, GraphLayers>(),
		     py::arg("format"), py::arg("usage"), py::arg("extent") = GraphExtent::Render,
		     py::arg("layers") = GraphLayers::Single)
		.def_readwrite("format", &GraphOutputTag::format).def_readwrite("usage", &GraphOutputTag::usage)
		.def_readwrite("extent", &GraphOutputTag::extent).def_readwrite("layers", &GraphOutputTag::layers);
}

} // namespace

void RegisterGraphBindings(py::module_& render)
{
	RegisterTags(render);
	py::class_<Edge>(render, "GraphEdge")
		.def_readonly("from_node", &Edge::fromNode).def_readonly("from_port", &Edge::fromPort)
		.def_readonly("to_node", &Edge::toNode).def_readonly("to_port", &Edge::toPort);
	py::class_<CPUGraphDiagnostic>(render, "GraphDiagnostic")
		.def_readonly("node", &CPUGraphDiagnostic::node)
		.def_readonly("port", &CPUGraphDiagnostic::port)
		.def_readonly("message", &CPUGraphDiagnostic::message);
	py::class_<SocketProxy>(render, "GraphSocket")
		.def_property_readonly("name", [](const SocketProxy& s) { return s.Endpoint().port; })
		.def_property_readonly("node", [](const SocketProxy& s) { return s.Endpoint().node; })
		.def_property_readonly("type", [](const SocketProxy& s) -> std::optional<std::string> {
			const auto* port = s.Port();
			return port ? std::optional(port->type) : std::nullopt;
		})
		.def_property_readonly("source", &SocketProxy::Source)
		.def_property("tag", [](const SocketProxy& s) -> std::optional<GraphOutputTag> {
			const auto* port = s.Port();
			return port ? port->tag : std::nullopt;
		}, &SocketProxy::SetTag);
	py::class_<NodeProxy>(render, "GraphNode")
		.def_property_readonly("name", [](const NodeProxy& n) { return n.Get().name; })
		.def_property_readonly("uid", [](const NodeProxy& n) { n.Get(); return n.uid; })
		.def_property_readonly("kind", [](const NodeProxy& n) { return n.Get().data.Kind(); })
		.def_property_readonly("category", [](const NodeProxy& n) { return n.Get().data.Data() ? "data" : "pass"; })
		.def_property_readonly("inputs", [](const NodeProxy& n) { return NodeSockets(n, n.Get().inputs, SocketKind::Input); })
		.def_property_readonly("outputs", [](const NodeProxy& n) { return NodeSockets(n, n.Get().outputs, SocketKind::Output); })
		.def_property("output_tags", [](const NodeProxy& n) {
			std::map<std::string, GraphOutputTag> tags;
			for (const auto& output : n.Get().outputs)
				if (output->data.tag)
					tags.emplace(output->name, *output->data.tag);
			return tags;
		}, [](const NodeProxy& n, const std::map<std::string, GraphOutputTag>& tags) {
			for (const auto& [name, tag] : tags)
				SocketProxy{n, name, SocketKind::Output}.SetTag(tag);
		})
		.def_property("shader", [](const NodeProxy& n) -> std::optional<ShaderProxy> {
			const auto* pass = n.Get().data.Pass();
			if (pass && pass->shader)
				return ShaderProxy(pass->shader->GetObjectID(), n.graph.view);
			return std::nullopt;
		}, [](const NodeProxy& n, const std::optional<ShaderProxy>& shader) {
			n.graph.RequireEditable();
			if (shader)
				shader->Resolve();
			EmitCheckedEvent(n.graph, editor::intent::SetRenderGraphShader{n.Get().name, shader ? std::optional(shader->uid) : std::nullopt});
		})
		.def("create_shader", [](const NodeProxy& n) {
			n.graph.RequireEditable();
			int uid = 0;
			EmitCheckedEvent(n.graph, editor::intent::CreateRenderGraphShader{n.Get().name, &uid});
			return ShaderProxy(uid, n.graph.view);
		}, "Create this pass's editable shader from its primary built-in recipe.");
	py::class_<GraphProxy>(render, "RenderGraph")
		.def_property_readonly("uid", [](const GraphProxy& g) { return g.Read().uid; })
		.def_property_readonly("nodes", [](const GraphProxy& g) {
			py::dict nodes;
			for (const auto& node : g.Topology().nodes)
				nodes[py::str(node->name)] = py::cast(NodeProxy(g, node.get()));
			return nodes;
		})
		.def_property_readonly("edges", [](const GraphProxy& g) {
			std::vector<Edge> edges;
			for (const auto* link : g.Topology().Connections())
				edges.push_back({link->from->owner->name, link->from->name, link->to->owner->name, link->to->name});
			return edges;
		})
		.def_property_readonly("outputs", [](const GraphProxy& g) {
			g.Topology();
			py::dict outputs;
			for (const auto name : kSceneOutputNames)
				outputs[py::str(name)] = py::cast(SocketProxy{NodeProxy(g, nullptr), std::string(name), SocketKind::SceneOutput});
			return outputs;
		})
		.def("validate", [](const GraphProxy& g) {
			if (!g.view || !g.view->ctx || !g.view->ctx->graphDiagnostics)
				throw std::runtime_error("No render graph is available for validation");
			return g.view->ctx->graphDiagnostics();
		})
		.def("publish", [](const GraphProxy& g) {
			g.RequireEditable();
			std::vector<CPUGraphDiagnostic> diagnostics;
			EmitCheckedEvent(g, editor::intent::PublishRenderGraph{&diagnostics});
			return diagnostics;
		}, "Validate compiled shaders and request publication when this script succeeds; returns diagnostics.")
		.def("create", [](GraphProxy& g) -> GraphProxy& {
			EmitCheckedEvent(g, editor::intent::CreateRenderGraph{});
			if (!g.Read().uid)
				throw std::runtime_error("No project graph was created");
			return g;
		}, py::return_value_policy::reference, "Create the editable project graph if needed and return it.")
		.def("add", [](const GraphProxy& g, const std::string& kind, const std::string& id) {
			g.RequireEditable();
			std::string created;
			EmitCheckedEvent(g, editor::intent::AddRenderGraphNode{kind, id, &created});
			return NodeProxy(g, &g.FindNode(created));
		}, py::arg("kind"), py::arg("id") = "")
		.def("add_template", [](const GraphProxy& g, const std::string& templateId,
		                       const std::string& id, float x, float y) {
			const auto current = g.Read();
			editor::intent::AddGraphDocumentTemplate request{
				{current.projectEpoch, current.uid.value_or(0), current.revision}, templateId, id, 0, x, y};
			std::string created;
			request.createdId = &created;
			EmitCheckedEvent(g, request);
			return NodeProxy(g, &g.FindNode(created));
		}, py::arg("template_id"), py::arg("id") = "", py::arg("x") = 0.0f, py::arg("y") = 0.0f)
		.def("apply_template", [](GraphProxy& g, const std::string& templateId) -> GraphProxy& {
			const auto current = g.Read();
			editor::intent::ApplyGraphDocumentTemplate request{
				{current.projectEpoch, current.uid.value_or(0), current.revision}, templateId};
			EmitCheckedEvent(g, request);
			g.generations->active.clear();
			return g;
		}, py::arg("template_id"), py::return_value_policy::reference)
		.def("remove", [](const GraphProxy& g, const std::string& id) {
			g.RequireEditable();
			EmitCheckedEvent(g, editor::intent::RemoveRenderGraphNode{id});
			g.generations->active.erase(id);
		}, py::arg("id"))
		.def("rename", [](const GraphProxy& g, const std::string& oldName, const std::string& newName) {
			g.RequireEditable();
			EmitCheckedEvent(g, editor::intent::RenameRenderGraphNode{oldName, newName});
			return NodeProxy(g, &g.FindNode(newName));
		}, py::arg("old"), py::arg("new"))
		.def("connect", [](const GraphProxy& g, const SocketProxy& source, const SocketProxy& dest) {
			g.RequireEditable();
			if (source.kind != SocketKind::Output || dest.kind == SocketKind::Output)
				throw py::value_error("Connect a pass output to a pass input or a scene output");
			EmitCheckedEvent(g, editor::intent::ConnectRenderGraph{source.Endpoint(), dest.Endpoint()});
		}, py::arg("source"), py::arg("destination"))
		.def("disconnect", [](const GraphProxy& g, const SocketProxy& dest) {
			g.RequireEditable();
			if (dest.kind == SocketKind::Output)
				throw py::value_error("Disconnect a pass input or a scene output");
			EmitCheckedEvent(g, editor::intent::DisconnectRenderGraph{dest.Endpoint()});
		}, py::arg("destination"));
}

void InstallGraphProxy(py::module_& render, const ScriptView* view)
{
	render.attr("graph") = py::cast(GraphProxy{{0, view}, std::make_shared<NodeGenerations>()});
}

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
