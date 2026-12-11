/**
 * @file RenderGraphData.cpp
 * @brief Default document and hash.
 */

#include "asset/data/RenderGraphData.hpp"
#include "asset/data/render_graph/PortSource.hpp"
#include "asset/data/ShaderData.hpp"

#include "asset/data/render_graph/PassKinds.hpp"
#include "asset/data/render_graph/DataKinds.hpp"
#include "asset/data/render_graph/PortSource.hpp"

#include <algorithm>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace neurus {

CPUNode CPUNode::ForKind(std::string kind)
{
	CPUNode node;
	if (FindDataKind(kind)) node.payload = DataNode{std::move(kind)};
	else node.payload = PassNode{std::move(kind), {}};
	return node;
}

using NodeType  = RenderGraphData::NodeType;
using InSocket  = RenderGraphData::SocketInT;
using OutSocket = RenderGraphData::SocketOutT;

std::optional<GraphOutputTag> BuiltInOutputTag(std::string_view kind, std::string_view port)
{
	struct Output
	{
		std::string_view kind;
		std::string_view port;
		GraphOutputTag tag;
	};
	static constexpr Output tags[] = {
		{"Camera", "camera", {GraphFormat::None, GraphUsage::Logical}},
		{"GeometryPass", "gPosition", {GraphFormat::Rgba16f,    GraphUsage::ColorSampled}},
		{"GeometryPass", "gNormal", {GraphFormat::Rgba16f,    GraphUsage::ColorSampled}},
		{"GeometryPass", "gAlbedo", {GraphFormat::Rgba8Srgb,  GraphUsage::ColorSampled}},
		{"GeometryPass", "gMetallicRoughness", {GraphFormat::Rgba8Unorm, GraphUsage::ColorSampled}},
		{"GeometryPass", "gEmissionColor", {GraphFormat::Rgba16f, GraphUsage::ColorSampled}},
		{"GeometryPass", "gEmissionStrength", {GraphFormat::R32Sfloat, GraphUsage::ColorSampled}},
		{"GeometryPass", "gObjectID", {GraphFormat::R32Uint,    GraphUsage::ColorSampled}},
		{"GeometryPass", "depth", {GraphFormat::D32Sfloat,  GraphUsage::DepthSampled}},
		{"ShadowDepthPass", "point_shadow", {GraphFormat::None, GraphUsage::Logical}},
		{"ShadowDepthPass", "sun_shadow", {GraphFormat::None, GraphUsage::Logical}},
		{"ShadowDepthPass", "spot_shadow", {GraphFormat::None, GraphUsage::Logical}},
		{"ShadowIntensityPass", "outputShadow", {GraphFormat::R8Unorm, GraphUsage::StorageSampled,
		                  GraphExtent::Render, GraphLayers::Lights}},
		{"SSAOPass", "outputSSAO", {GraphFormat::R8Unorm, GraphUsage::StorageSampled}},
		{"LightingPass", "outputImage", {GraphFormat::Rgba16f, GraphUsage::StorageSampled}},
		{"ComposePass", "outputComposed", {GraphFormat::Rgba16f, GraphUsage::StorageSampled}},
		{"FXAAPass", "outputFXAA", {GraphFormat::Rgba16f, GraphUsage::StorageSampled}},
		{"CustomComputePass", "outputImage", {GraphFormat::Rgba16f, GraphUsage::StorageSampled}},
	};
	for (const auto& output : tags)
		if (output.kind == kind && output.port == port)
			return output.tag;
	return {};
}

RenderGraphData::RenderGraphData(const IPortSource& ports)
{
	const auto addNode = [this, &ports](
		const std::string& name, const std::string& pass, float x, float y) -> NodeType*
	{
		const auto* dataKind = FindDataKind(pass);
		const CPUPorts* passPorts = dataKind ? &dataKind->ports : ports.FindPassPorts(pass);
		if (!passPorts)
		{
			throw std::runtime_error(
				"No ports for built-in pass '" + pass + "'");
		}

		CPUNode data = CPUNode::ForKind(pass);
		data.x = x;
		data.y = y;
		NodeType* node = AddNode(name, data);
		node->id = name;

		for (auto input : passPorts->Inputs())
		{
			input.tag.reset();
			auto* socket = node->AddInput(input.name);
			socket->id = input.name;
			socket->data = std::move(input);
		}

		for (auto output : passPorts->Outputs())
		{
			output.tag = BuiltInOutputTag(pass, output.name);
			auto* socket = node->AddOutput(output.name);
			socket->id = output.name;
			socket->data = std::move(output);
		}

		return node;
	};

	const auto connect = [this](NodeType& from, const std::string& fromPort,
	                            NodeType& to, const std::string& toPort)
	{
		OutSocket* output = from.FindOutput(fromPort);
		InSocket* input   = to.FindInput(toPort);
		if (!output || !input || !Connect(output, input))
		{
			throw std::runtime_error(
				"Invalid default graph edge '" + from.name + "."
				+ fromPort + " -> " + to.name + "." + toPort + "'");
		}
	};

	// Layout and display aliases belong to the default document, alongside its topology.
	NodeType* geometry = addNode("geometry", "GeometryPass", 0, 0);
	geometry->data.alias = "Geometry";
	geometry->data.inputAliases = {{"camera", "Camera"}};
	geometry->data.outputAliases = {
		{"gPosition", "Position"}, {"gNormal", "Normal"}, {"gAlbedo", "Base Color"},
		{"gMetallicRoughness", "Metallic / Roughness"}, {"gObjectID", "Object ID"}, {"depth", "Depth"},
		{"gEmissionColor", "Emission Color"}, {"gEmissionStrength", "Emission Strength"}};

	NodeType* shadowDepth = addNode("shadow_depth", "ShadowDepthPass", 0, 300);
	shadowDepth->data.alias = "Shadow Depth";
	shadowDepth->data.outputAliases = {
		{"point_shadow", "Point Shadow"}, {"sun_shadow", "Sun Shadow"}, {"spot_shadow", "Spot Shadow"}};

	NodeType* shadowIntensity = addNode("shadow_intensity", "ShadowIntensityPass", 400, 0);
	shadowIntensity->data.alias = "Shadow Mapping";
	shadowIntensity->data.inputAliases = {
		{"gPosition", "Position"}, {"u_ShadowCube", "Point Shadow"},
		{"u_SunShadowMap", "Sun Shadow"}, {"spot_shadow", "Spot Shadow"}};
	shadowIntensity->data.outputAliases = {{"outputShadow", "Shadows"}};

	NodeType* ssao = addNode("ssao", "SSAOPass", 400, 260);
	ssao->data.alias = "Ambient Occlusion";
	ssao->data.inputAliases = {{"gPosition", "Position"}, {"gNormal", "Normal"}, {"gAlpha", "Opacity"}};
	ssao->data.outputAliases = {{"outputSSAO", "Occlusion"}};

	NodeType* lighting = addNode("lighting", "LightingPass", 820, 0);
	lighting->data.alias = "Lighting";
	lighting->data.inputAliases = {
		{"gPosition", "Position"}, {"gNormal", "Normal"}, {"gAlbedo", "Base Color"},
		{"gMetallicRoughness", "Metallic / Roughness"}, {"U_AO", "Occlusion"},
		{"U_Irradiance", "Diffuse IBL"}, {"U_Prefiltered", "Specular IBL"}, {"U_ShadowArray", "Shadows"},
		{"U_LTC1", "LTC Matrix"}, {"U_LTC2", "LTC Amplitude"}};
	lighting->data.outputAliases = {{"outputImage", "HDR Color"}};

	NodeType* compose = addNode("compose", "ComposePass", 1240, 0);
	compose->data.alias = "Composition";
	compose->data.inputAliases = {{"gHDRColor", "HDR Color"},
		{"gEmissionColor", "Emission Color"}, {"gEmissionStrength", "Emission Strength"}};
	compose->data.outputAliases = {{"outputComposed", "Color"}};

	NodeType* fxaa = addNode("fxaa", "FXAAPass", 1580, 0);
	fxaa->data.alias = "Anti-aliasing (FXAA)";
	fxaa->data.inputAliases = {{"gInput", "Color"}};
	fxaa->data.outputAliases = {{"outputFXAA", "Color"}};
	NodeType* camera = addNode("camera", "Camera", -340, 0);
	camera->data.alias = "Camera";
	camera->data.outputAliases = {{"camera", "Camera"}};
	connect(*camera, "camera", *geometry, "camera");

	// Geometry fans out to SSAO, shadow intensity and lighting.
	connect(*geometry, "gPosition", *ssao, "gPosition");
	connect(*geometry, "gNormal", *ssao, "gNormal");
	connect(*geometry, "gAlbedo", *ssao, "gAlpha");
	connect(*geometry, "gPosition", *shadowIntensity, "gPosition");

	// Each light type has its own dependency, even when shaders are shared.
	connect(*shadowDepth, "point_shadow", *shadowIntensity, "u_ShadowCube");
	connect(*shadowDepth, "sun_shadow", *shadowIntensity, "u_SunShadowMap");
	connect(*shadowDepth, "spot_shadow", *shadowIntensity, "spot_shadow");

	connect(*geometry, "gPosition", *lighting, "gPosition");
	connect(*geometry, "gNormal", *lighting, "gNormal");
	connect(*geometry, "gAlbedo", *lighting, "gAlbedo");
	connect(*geometry, "gMetallicRoughness", *lighting, "gMetallicRoughness");
	connect(*ssao, "outputSSAO", *lighting, "U_AO");
	connect(*shadowIntensity, "outputShadow", *lighting, "U_ShadowArray");

	connect(*lighting, "outputImage", *compose, "gHDRColor");
	connect(*geometry, "gEmissionColor", *compose, "gEmissionColor");
	connect(*geometry, "gEmissionStrength", *compose, "gEmissionStrength");
	connect(*compose, "outputComposed", *fxaa, "gInput");

	sceneOutputs["color"] = {fxaa->name, "outputFXAA"};
	sceneOutputs["depth"] = {geometry->name, "depth"};
	sceneOutputs["object_id"] = {geometry->name, "gObjectID"};
}

std::uint64_t RenderGraphData::Hash() const
{
	constexpr std::uint64_t kOffset = 14695981039346656037ull;
	constexpr std::uint64_t kPrime  = 1099511628211ull;

	std::uint64_t hash = kOffset;

	const auto hashString = [&hash](const std::string_view text)
	{
		for (const char ch : text)
		{
			hash ^= static_cast<unsigned char>(ch);
			hash *= kPrime;
		}
		// A separator keeps "ab" + "c" distinct from "a" + "bc".
		hash ^= 0xFFu;
		hash *= kPrime;
	};

	const auto hashByte = [&hash](const unsigned char value)
	{
		hash ^= value;
		hash *= kPrime;
	};

	hashByte(0x01);
	hashString(std::to_string(nodes.size()));
	for (const auto& node : nodes)
	{
		hashByte(0x02);
		hashString(node->name);
		hashString(node->data.Kind());
		hashString(node->data.Data() ? "data" : "pass");
		if (const auto* pass = node->data.Pass(); pass && pass->shader)
		{
			hashByte(0x08);
			hashString(std::to_string(pass->shader->GetObjectID()));
		}
		else
		{
			hashByte(0x09);
		}
		const auto hashPort = [&](const CPUPort& port)
		{
			hashString(port.name);
			hashString(port.type);
			hashByte(static_cast<unsigned char>(port.direction));
			hashString(std::to_string(port.binding));
			hashString(std::to_string(port.location));
		};
		hashString(std::to_string(node->inputs.size()));
		for (const auto& input : node->inputs)
		{
			hashString(input->name);
			hashPort(input->data);
		}
		hashString(std::to_string(node->outputs.size()));
		for (const auto& output : node->outputs)
		{
			hashByte(0x03);
			hashString(output->name);
			hashPort(output->data);
			if (output->data.tag)
			{
				hashByte(0x04);
				hashByte(static_cast<unsigned char>(output->data.tag->format));
				hashByte(static_cast<unsigned char>(output->data.tag->usage));
				hashByte(static_cast<unsigned char>(output->data.tag->extent));
				hashByte(static_cast<unsigned char>(output->data.tag->layers));
			}
			else
			{
				hashByte(0x05);
			}
		}
	}

	hashByte(0x06);
	for (const auto* connection : Connections())
	{
		hashByte(0x07);
		hashString(connection->from->owner->name);
		hashString(connection->from->name);
		hashString(connection->to->owner->name);
		hashString(connection->to->name);
	}

	for (const auto& [name, endpoint] : sceneOutputs)
	{
		hashString(name);
		hashString(endpoint.node);
		hashString(endpoint.port);
	}
	return hash;
}

std::unique_ptr<RenderGraphData> RenderGraphData::Clone() const
{
	auto copy = std::make_unique<RenderGraphData>();
	copy->nodes = CloneGraph<GraphT>(*this).nodes;
	copy->sceneOutputs = sceneOutputs;
	copy->selections.RestoreState(selections.GetSelectedList(), selections.GetActiveObject());
	return copy;
}

void RenderGraphData::SwapContents(RenderGraphData& other) noexcept
{
	nodes.swap(other.nodes);
	sceneOutputs.swap(other.sceneOutputs);
	std::swap(selections, other.selections);
}

std::set<std::string> RenderGraphData::ActiveNodes() const
{
	std::vector<const NodeType*> pending;
	for (const auto& [name, endpoint] : sceneOutputs)
		if (const auto* node = FindNode(endpoint.node)) pending.push_back(node);
	std::set<std::string> active;
	while (!pending.empty())
	{
		const auto* node = pending.back();
		pending.pop_back();
		if (!active.insert(node->name).second)
			continue;
		for (const auto& input : node->inputs)
			if (input->IsConnected())
				pending.push_back(input->incoming.from->owner);
	}
	return active;
}

CPUPorts WithShaderPortNames(const CPUPorts& builtin, const CPUPorts& shaderPorts)
{
	CPUPorts result;
	result.kind = builtin.kind;
	result.problems = builtin.problems;
	result.problems.insert(result.problems.end(), shaderPorts.problems.begin(), shaderPorts.problems.end());
	for (const auto& port : shaderPorts.ports)
	{
		if (!builtin.FindRole(port))
		{
			if (IsDataResourceInput(port))
				result.Add(port);
			else
				result.problems.push_back("unsupported shader port '" + port.name + "'");
		}
	}
	for (auto role : builtin.ports)
	{
		if (const auto* port = shaderPorts.FindRole(role))
			role.name = port->name;
		result.Add(role);
	}
	return result;
}

CPUPorts EffectivePassPorts(const CPUNode& node, const IPortSource& catalog)
{
	if (const auto* data = node.Data())
	{
		const auto* kind = FindDataKind(data->kind);
		if (!kind) throw std::invalid_argument("unknown data kind '" + data->kind + "'");
		return kind->ports;
	}
	const auto& pass = *node.Pass();
	const auto* builtin = catalog.FindPassPorts(pass.kind);
	if (!builtin) throw std::invalid_argument("unknown pass kind '" + pass.kind + "'");
	if (!pass.shader) return *builtin;
	const ShaderData* shaders[] = {pass.shader.get()};
	if (pass.kind == "CustomComputePass") return ExtractPassPorts(pass.kind, shaders);
	return WithShaderPortNames(*builtin, ExtractPassPorts(pass.kind, shaders));
}

bool HasDataInputExtensions(const RenderGraphData::NodeType& node, const IPortSource& catalog)
{
	if (!node.data.Pass()) return false;
	const auto* builtin = catalog.FindPassPorts(node.data.Kind());
	if (!builtin) return false;
	const auto extension = [&](const CPUPort& port) {
		return IsDataResourceInput(port) && !builtin->FindRole(port);
	};
	if (std::ranges::any_of(node.inputs, [&](const auto& socket) { return extension(socket->data); }))
		return true;
	const auto ports = EffectivePassPorts(node.data, catalog);
	return std::ranges::any_of(ports.ports, extension);
}

void ReconcilePassPorts(RenderGraphData& graph, RenderGraphData::NodeType& node, const CPUPorts& ports)
{
	if (!ports.problems.empty())
		throw std::invalid_argument(node.name + ": " + ports.problems.front());
	if (node.data.Kind() == "CustomComputePass"
	    || std::ranges::any_of(ports.ports, IsDataResourceInput)
	    || std::ranges::any_of(node.inputs, [](const auto& socket) { return IsDataResourceInput(socket->data); }))
	{
		// Keep connected obsolete sockets as diagnostics, so draft interface edits
		// cannot discard user wiring and undo can restore the original contract.
		const auto findPort = [&](const auto& socket) -> const CPUPort* {
			if (const auto* named = ports.Find(socket->name, socket->data.direction);
			    named && named->type == socket->data.type)
				return named;
			const auto* role = ports.FindRole(socket->data);
			if (role && role->name != socket->name
			    && (role->direction == PortDirection::Input ? node.FindInput(role->name) != nullptr
			                                              : node.FindOutput(role->name) != nullptr))
				return nullptr;
			return role;
		};
		const auto selectedOutput = [&](const auto& socket) {
			return std::ranges::any_of(graph.sceneOutputs, [&](const auto& output) {
				return output.second.node == node.name && output.second.port == socket->name;
			});
		};
		for (size_t i = node.inputs.size(); i > 0; --i)
			if (!findPort(node.inputs[i - 1]) && !node.inputs[i - 1]->IsConnected())
				node.inputs.erase(node.inputs.begin() + i - 1);
		for (size_t i = node.outputs.size(); i > 0; --i)
			if (!findPort(node.outputs[i - 1]) && node.outputs[i - 1]->targets.empty() && !selectedOutput(node.outputs[i - 1]))
				node.outputs.erase(node.outputs.begin() + i - 1);
		const auto oldOutputs = graph.sceneOutputs;
		const auto reconcile = [&](auto& sockets, auto& aliases) {
			// A shader edit may temporarily remove a socket. Keep its display alias
			// so undoing that edit can restore the label with the declaration.
			auto renamedAliases = aliases;
			for (auto& socket : sockets)
			{
				const auto* port = findPort(socket);
				const auto name = port ? port->name : socket->name;
				if (const auto alias = aliases.find(socket->name); alias != aliases.end() && name != socket->name)
				{
					renamedAliases.erase(socket->name);
					renamedAliases.insert_or_assign(name, alias->second);
				}
				if (!port)
					continue;
				if (port->direction == PortDirection::Output)
					for (auto& [key, endpoint] : graph.sceneOutputs)
						if (endpoint.node == node.name && oldOutputs.at(key).port == socket->name)
							endpoint.port = port->name;
				socket->name = socket->id = port->name;
				const auto tag = socket->data.tag;
				socket->data = *port;
				if (node.data.Kind() != "CustomComputePass" && port->direction == PortDirection::Output)
					socket->data.tag = tag;
			}
			aliases = std::move(renamedAliases);
		};
		reconcile(node.inputs, node.data.inputAliases);
		reconcile(node.outputs, node.data.outputAliases);
		for (const auto& port : ports.Inputs())
			if (!node.FindInput(port.name))
			{
				auto* socket = node.AddInput(port.name);
				socket->id = port.name;
				socket->data = port;
			}
		for (const auto& port : ports.Outputs())
			if (!node.FindOutput(port.name))
			{
				auto* socket = node.AddOutput(port.name);
				socket->id = port.name;
				socket->data = port;
			}
		return;
	}
	const auto roleFor = [&](const auto& socket) {
		return ports.FindRole(socket->data);
	};
	const auto validate = [&](const auto& sockets) {
		for (const auto& socket : sockets)
			if (!roleFor(socket))
				throw std::invalid_argument(node.name + "." + socket->name + ": incompatible shader socket");
	};
	validate(node.inputs);
	validate(node.outputs);

	const auto oldOutputs = graph.sceneOutputs;
	const auto reconcile = [&](auto& sockets, auto& aliases)
	{
		std::map<std::string, std::string> renamedAliases;
		for (auto& socket : sockets)
		{
			const auto* port = roleFor(socket);
			if (const auto alias = aliases.find(socket->name); alias != aliases.end())
				renamedAliases.emplace(port->name, alias->second);
			if (port->direction == PortDirection::Output)
			{
				for (auto& [name, endpoint] : graph.sceneOutputs)
					if (endpoint.node == node.name && oldOutputs.at(name).port == socket->name)
						endpoint.port = port->name;
			}
			socket->name = socket->id = socket->data.name = port->name;
		}
		aliases = std::move(renamedAliases);
	};
	reconcile(node.inputs, node.data.inputAliases);
	reconcile(node.outputs, node.data.outputAliases);
}

} // namespace neurus
