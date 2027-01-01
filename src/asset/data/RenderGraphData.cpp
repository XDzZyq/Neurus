/**
 * @file RenderGraphData.cpp
 * @brief Default document and hash.
 */

#include "asset/data/RenderGraphData.hpp"
#include "asset/data/RenderGraphNodeData.hpp"
#include "asset/ResourceManager.hpp"
#include "asset/data/NeuralManifest.hpp"
#include "asset/data/render_graph/PortSource.hpp"
#include "asset/data/ShaderData.hpp"

#include "asset/data/render_graph/PassKinds.hpp"
#include "asset/data/render_graph/DataKinds.hpp"
#include "asset/data/render_graph/PortSource.hpp"

#include <algorithm>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_set>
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
		{"Environment", "irradiance", {GraphFormat::None, GraphUsage::Logical}},
		{"Environment", "prefiltered", {GraphFormat::None, GraphUsage::Logical}},
		{"AreaLightLUT", "ltc1", {GraphFormat::None, GraphUsage::Logical}},
		{"AreaLightLUT", "ltc2", {GraphFormat::None, GraphUsage::Logical}},
		{"LightingData", "pointLights", {GraphFormat::None, GraphUsage::Logical}},
		{"LightingData", "sunLights", {GraphFormat::None, GraphUsage::Logical}},
		{"LightingData", "spotLights", {GraphFormat::None, GraphUsage::Logical}},
		{"LightingData", "areaLights", {GraphFormat::None, GraphUsage::Logical}},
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

static CPUPorts FixedPassPorts(std::string_view name)
{
	CPUPorts ports;
	ports.kind = name;
	// Fixed shader roles are declared here so loading and mounting a node never
	// compiles shaders or accepts resource-authored roles as their own contract.
	const auto input = [&ports](std::string_view key, std::string_view type, uint32_t binding,
	                          uint32_t location = 0, bool optional = false) {
		ports.Add({std::string(key), PortDirection::Input, std::string(type), binding, location,
		           std::nullopt, optional});
	};
	const auto output = [&ports, name](std::string_view key, std::string_view type, uint32_t binding,
	                                uint32_t location = 0) {
		ports.Add({std::string(key), PortDirection::Output, std::string(type), binding, location,
		           BuiltInOutputTag(name, key)});
	};
	if (name == "GeometryPass")
	{
		input("camera", "CameraUBO", 0);
		output("gPosition", "vec4", 0, 0);
		output("gNormal", "vec4", 0, 1);
		output("gAlbedo", "vec4", 0, 2);
		output("gMetallicRoughness", "vec4", 0, 3);
		output("gObjectID", "uint", 0, 4);
		output("gEmissionColor", "vec3", 0, 5);
		output("gEmissionStrength", "float", 0, 6);
		output("depth", "d32_sfloat", 0);
	}
	else if (name == "ShadowDepthPass")
	{
		output("point_shadow", "logical", 0, 0);
		output("sun_shadow", "logical", 0, 1);
		output("spot_shadow", "logical", 0, 2);
	}
	else if (name == "ShadowIntensityPass")
	{
		input("gPosition", "sampler2D", 0);
		input("u_ShadowCube", "samplerCube", 1);
		input("u_SunShadowMap", "sampler2D", 1);
		input("spot_shadow", "logical", 0, 2);
		output("outputShadow", "image2DArray", 2);
	}
	else if (name == "SSAOPass")
	{
		input("gPosition", "sampler2D", 0);
		input("gNormal", "sampler2D", 1);
		input("gAlpha", "sampler2D", 2);
		output("outputSSAO", "image2D", 3);
	}
	else if (name == "LightingPass")
	{
		input("gPosition", "sampler2D", 0);
		input("gNormal", "sampler2D", 1);
		input("gAlbedo", "sampler2D", 2);
		input("gMetallicRoughness", "sampler2D", 3);
		output("outputImage", "image2D", 4);
		input("LightBuffer", "StorageBuffer", 5, 0, /*optional=*/true);
		input("SunLightBuffer", "StorageBuffer", 6, 0, /*optional=*/true);
		input("U_AO", "sampler2D", 7);
		input("U_Irradiance", "samplerCube", 8);
		input("U_Prefiltered", "samplerCube", 9);
		input("U_ShadowArray", "sampler2DArray", 10);
		input("SpotLightBuffer", "StorageBuffer", 11, 0, /*optional=*/true);
		input("AreaLightBuffer", "StorageBuffer", 12, 0, /*optional=*/true);
		input("U_LTC1", "sampler2D", 13);
		input("U_LTC2", "sampler2D", 14);
	}
	else if (name == "ComposePass")
	{
		input("gHDRColor", "sampler2D", 0);
		input("gEmissionColor", "sampler2D", 2);
		input("gEmissionStrength", "sampler2D", 3);
		output("outputComposed", "image2D", 1);
	}
	else if (name == "FXAAPass")
	{
		input("gInput", "sampler2D", 0);
		output("outputFXAA", "image2D", 1);
	}
	else throw std::invalid_argument("Unknown fixed pass kind: " + std::string(name));
	return ports;
}

void ValidateNodeInterface(const RenderGraphNodeData& definition)
{
	const auto validateKeys = [](const auto& sockets) {
		std::unordered_set<std::string_view> keys;
		for (const auto& socket : sockets)
			if (socket.name.empty() || !keys.insert(socket.name).second)
				throw std::invalid_argument("Empty or duplicate graph port key: " + socket.name);
	};
	validateKeys(definition.inputs);
	validateKeys(definition.outputs);
	if (const auto* data = definition.Data())
	{
		const auto* kind = FindDataKind(data->kind);
		if (!kind) throw std::invalid_argument("Unknown graph data kind: " + data->kind);
		auto outputs = kind->ports.Outputs();
		for (auto& output : outputs) output.tag = BuiltInOutputTag(data->kind, output.name);
		if (definition.inputs != kind->ports.Inputs() || definition.outputs != outputs)
			throw std::invalid_argument("Fixed data node interface differs from " + data->kind);
		return;
	}
	const auto* pass = definition.Pass();
	if (!pass || pass->kind == "CustomComputePass") return;
	const bool neural = pass->kind == "NeuralPass";
	const PassKindInfo* kind = neural ? nullptr : FindPassKind(pass->kind);
	if (!neural && !kind) return;
	CPUPorts expected;
	if (neural)
	{
		const auto* manifest = CompiledNeuralManifest(pass->shader.get());
		if (!manifest || manifest->outputs.empty())
			throw std::invalid_argument("NeuralPass requires a compiled neural shader manifest");
		expected = NeuralPassPorts(*manifest);
		// Manifest sockets must all be present and exact. Extra connected draft
		// sockets remain diagnostics until the graph is repaired or published.
		const auto matchesNeural = [&](const std::vector<CPUPort>& sockets, PortDirection direction) {
			for (const auto& socket : sockets)
			{
				if (socket.direction != direction) return false;
				const auto* role = expected.Find(socket.name, direction);
				if (role && (*role != socket)) return false;
			}
			for (const auto& role : expected.ports)
			{
				if (role.direction != direction) continue;
				const auto found = std::ranges::find_if(sockets, [&](const CPUPort& socket) {
					return socket.name == role.name;
				});
				if (found == sockets.end() || *found != role) return false;
			}
			return true;
		};
		if (matchesNeural(definition.inputs, PortDirection::Input)
		    && matchesNeural(definition.outputs, PortDirection::Output)) return;
		throw std::invalid_argument("NeuralPass interface differs from its compiled manifest");
	}
	expected = FixedPassPorts(pass->kind);
	const auto matches = [&](const CPUPorts& contract, bool rename) {
		if (definition.inputs.size() != contract.Inputs().size()
		    || definition.outputs.size() != contract.Outputs().size()) return false;
		std::vector<bool> matched(contract.ports.size(), false);
		const auto check = [&](const CPUPort& socket, PortDirection direction) {
			if (socket.direction != direction) return false;
			for (size_t i = 0; i < contract.ports.size(); ++i)
			{
				const auto& role = contract.ports[i];
				if (matched[i] || role.direction != direction || role.type != socket.type
				    || role.binding != socket.binding || role.location != socket.location
				    || role.tag != socket.tag || role.optional != socket.optional
				    || (!rename && role.name != socket.name)) continue;
				matched[i] = true;
				return true;
			}
			return false;
		};
		for (const auto& input : definition.inputs)
			if (!check(input, PortDirection::Input)) return false;
		for (const auto& output : definition.outputs)
			if (!check(output, PortDirection::Output)) return false;
		return true;
	};
	if (matches(expected, pass->shader != nullptr)) return;
	if (pass->shader && pass->shader->IsValid())
	{
		// An incompatible compiled selection may preserve its exact declared
		// sockets as a draft. It cannot authorize arbitrary saved descriptors.
		const ShaderData* shaders[] = {pass->shader.get()};
		auto declared = ExtractPassPorts(pass->kind, shaders);
		AddDeclaredPassPorts(declared, *kind);
		if (declared.problems.empty())
		{
			// A shader has no authority over fixed attachment formats; assign
			// output tags by canonical attachment where a role still matches, or
			// by output order for an incompatible shader's diagnostic draft.
			const auto fixedOutputs = expected.Outputs();
			size_t outputIndex = 0;
			for (auto& port : declared.ports)
				if (port.direction == PortDirection::Output)
				{
					if (const auto* role = expected.FindRole(port)) port.tag = role->tag;
					else if (outputIndex < fixedOutputs.size()) port.tag = fixedOutputs[outputIndex].tag;
					++outputIndex;
				}
			if (matches(declared, false)) return;
		}
	}
	throw std::invalid_argument("Fixed pass interface differs from " + pass->kind);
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
		{"U_LTC1", "LTC Matrix"}, {"U_LTC2", "LTC Amplitude"},
		{"LightBuffer", "Point Lights"}, {"SunLightBuffer", "Sun Lights"},
		{"SpotLightBuffer", "Spot Lights"}, {"AreaLightBuffer", "Area Lights"}};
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

	// Provider-owned IBL, LTC and light data endpoints.
	NodeType* environment = addNode("environment", "Environment", 400, 520);
	environment->data.alias = "Environment";
	environment->data.outputAliases = {
		{"irradiance", "Diffuse IBL"}, {"prefiltered", "Specular IBL"}};
	NodeType* areaLut = addNode("area_lut", "AreaLightLUT", 820, 260);
	areaLut->data.alias = "Area Light LUT";
	areaLut->data.outputAliases = {{"ltc1", "LTC Matrix"}, {"ltc2", "LTC Amplitude"}};
	NodeType* lightingData = addNode("lighting_data", "LightingData", 820, 520);
	lightingData->data.alias = "Lighting Data";
	lightingData->data.outputAliases = {
		{"pointLights", "Point Lights"}, {"sunLights", "Sun Lights"},
		{"spotLights", "Spot Lights"}, {"areaLights", "Area Lights"}};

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

	// External providers feed Lighting through data nodes.
	connect(*environment, "irradiance", *lighting, "U_Irradiance");
	connect(*environment, "prefiltered", *lighting, "U_Prefiltered");
	connect(*areaLut, "ltc1", *lighting, "U_LTC1");
	connect(*areaLut, "ltc2", *lighting, "U_LTC2");
	connect(*lightingData, "pointLights", *lighting, "LightBuffer");
	connect(*lightingData, "sunLights", *lighting, "SunLightBuffer");
	connect(*lightingData, "spotLights", *lighting, "SpotLightBuffer");
	connect(*lightingData, "areaLights", *lighting, "AreaLightBuffer");

	connect(*lighting, "outputImage", *compose, "gHDRColor");
	connect(*geometry, "gEmissionColor", *compose, "gEmissionColor");
	connect(*geometry, "gEmissionStrength", *compose, "gEmissionStrength");
	connect(*compose, "outputComposed", *fxaa, "gInput");

	sceneOutputs["color"] = {fxaa->name, "outputFXAA"};
	sceneOutputs["depth"] = {geometry->name, "depth"};
	sceneOutputs["object_id"] = {geometry->name, "gObjectID"};
	RegisterLocalNodes();
}

RenderGraphData::~RenderGraphData() = default;

void RenderGraphData::RegisterLocalNodes()
{
	if (!m_nodeUids.empty()) throw std::logic_error("Graph already has local node identities");
	for (const auto& node : nodes)
	{
		m_nodeUids.push_back(m_nextLocalUid++);
		auto definition = std::make_shared<RenderGraphNodeData>(node->name);
		definition->payload = node->data.payload;
		for (const auto& input : node->inputs)
		{
			auto port = input->data;
			port.name = input->name;
			definition->inputs.push_back(std::move(port));
		}
		for (const auto& output : node->outputs)
		{
			auto port = output->data;
			port.name = output->name;
			definition->outputs.push_back(std::move(port));
		}
		m_snapshotMembers.push_back(std::move(definition));
	}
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
	copy->m_nodeUids = m_nodeUids;
	copy->m_nextLocalUid = m_nextLocalUid;
	// Snapshots own independent definitions; never share mutable pooled node state.
	for (size_t i = 0; i < nodes.size(); ++i)
	{
		auto definition = std::make_shared<RenderGraphNodeData>();
		const auto& node = nodes[i];
		definition->name = i < members.size() ? members[i]->name
		                 : i < m_snapshotMembers.size() && m_snapshotMembers[i]
		                 ? m_snapshotMembers[i]->name : node->name;
		definition->payload = node->data.payload;
		for (const auto& input : node->inputs) definition->inputs.push_back(input->data);
		for (const auto& output : node->outputs) definition->outputs.push_back(output->data);
		copy->m_snapshotMembers.push_back(std::move(definition));
	}
	return copy;
}

void RenderGraphData::SwapContents(RenderGraphData& other) noexcept
{
	nodes.swap(other.nodes);
	sceneOutputs.swap(other.sceneOutputs);
	std::swap(selections, other.selections);
	members.swap(other.members);
	m_snapshotMembers.swap(other.m_snapshotMembers);
	m_nodeUids.swap(other.m_nodeUids);
	std::swap(m_nextLocalUid, other.m_nextLocalUid);
	for (auto& member : members) member->graphOwner = m_owner;
	for (auto& member : other.members) member->graphOwner = other.m_owner;
}

void RenderGraphData::ReplaceContents(RenderGraphData& prepared) noexcept
{
	SwapContents(prepared);
	for (auto& member : prepared.members)
		if (std::ranges::none_of(members, [&](const auto& current) { return current.id() == member.id(); }))
			member->graphOwner.reset();
}

void RenderGraphData::RestoreOwned(const project::RenderGraphRecord& record, const IResourceResolver& pool)
{
	if (!project::RestoreGraph(*this, record, pool))
		throw std::invalid_argument("Invalid graph topology");
}

RenderGraphData::NodeType* RenderGraphData::Mount(const std::shared_ptr<RenderGraphNodeData>& definition)
{
	return MountAt(definition, nodes.size());
}

RenderGraphData::NodeType* RenderGraphData::MountAt(
	const std::shared_ptr<RenderGraphNodeData>& definition, std::size_t index)
{
	return MountAt(definition, index, definition ? definition->name : std::string{});
}

RenderGraphData::NodeType* RenderGraphData::MountAt(
	const std::shared_ptr<RenderGraphNodeData>& definition, std::size_t index,
	const std::string& localName)
{
	if (index > nodes.size()) throw std::out_of_range("Graph node insertion index is out of range");
	if (!definition || definition->GetObjectID() <= 0)
		throw std::invalid_argument("Mount requires a pooled node definition");
	ValidateNodeInterface(*definition);
	if (std::ranges::any_of(members, [&](const auto& member) { return member.id() == definition->GetObjectID(); }))
		throw std::invalid_argument("Node UID already mounted in graph");
	if (!definition->graphOwner.expired())
		throw std::invalid_argument("Node UID already belongs to another graph");
	if (localName.empty() || FindNode(localName))
		throw std::invalid_argument("Invalid or duplicate graph-local node name");
	if (members.size() != nodes.size() || m_nodeUids.size() != nodes.size()
	    || m_snapshotMembers.size() != nodes.size())
		throw std::logic_error("Graph membership is not aligned with nodes");
	CPUNode data;
	data.payload = definition->payload;
	auto constructed = std::make_unique<NodeType>();
	auto* node = constructed.get();
	node->name = localName;
	node->data = std::move(data);
	node->id = localName;
	for (const auto& port : definition->inputs)
	{
		auto* socket = node->AddInput(port.name);
		socket->id = port.name;
		socket->data = port;
	}
	for (const auto& port : definition->outputs)
	{
		auto* socket = node->AddOutput(port.name);
		socket->id = port.name;
		socket->data = port;
	}
	// Reserve all four arrays before changing their ordering. Moving unique_ptr,
	// ResourceRef, shared_ptr and int is nonthrowing after these allocations.
	nodes.reserve(nodes.size() + 1);
	members.reserve(members.size() + 1);
	m_nodeUids.reserve(m_nodeUids.size() + 1);
	m_snapshotMembers.reserve(m_snapshotMembers.size() + 1);
	nodes.insert(nodes.begin() + index, std::move(constructed));
	members.insert(members.begin() + index, ResourceRef<RenderGraphNodeData>{definition});
	m_nodeUids.insert(m_nodeUids.begin() + index, definition->GetObjectID());
	m_snapshotMembers.insert(m_snapshotMembers.begin() + index, nullptr);
	definition->graphOwner = m_owner;
	return node;
}

void RenderGraphData::BindMember(const std::shared_ptr<RenderGraphNodeData>& definition)
{
	if (!definition || !definition->graphOwner.expired())
		throw std::invalid_argument("Node UID belongs to another graph");
	if (members.size() >= nodes.size() || members.size() >= m_nodeUids.size()
	    || m_nodeUids[members.size()] != definition->GetObjectID())
		throw std::invalid_argument("Node UID differs from graph membership");
	members.emplace_back(definition);
	definition->graphOwner = m_owner;
}

bool RenderGraphData::IsMounted(const RenderGraphNodeData& definition)
{
	return !definition.graphOwner.expired();
}

bool RenderGraphData::OwnsMember(const RenderGraphNodeData& definition) const
{
	return definition.graphOwner.lock() == m_owner;
}

void RenderGraphData::SyncMembers()
{
	if (members.size() != nodes.size()) throw std::logic_error("Graph membership does not match nodes");
	for (size_t i = 0; i < nodes.size(); ++i)
		SyncMember(*nodes[i]);
}

void RenderGraphData::SyncMember(const NodeType& node)
{
	const auto index = NodeIndex(&node);
	if (index >= nodes.size() || index >= members.size() || index >= m_nodeUids.size()
	    || index >= m_snapshotMembers.size() || members.size() != nodes.size()
	    || m_nodeUids.size() != nodes.size() || m_snapshotMembers.size() != nodes.size()
	    || !members[index] || members[index].id() != m_nodeUids[index]
	    || !OwnsMember(*members[index]))
		throw std::logic_error("Graph node has no aligned owned definition");
	const bool declaredDataKind = FindDataKind(node.data.Kind()) != nullptr;
	const bool storedDataPayload = node.data.Data() != nullptr;
	if (declaredDataKind != storedDataPayload)
		throw std::invalid_argument("Node pass/data kind is inconsistent");
	auto payload = node.data.payload;
	std::vector<CPUPort> inputs, outputs;
	inputs.reserve(node.inputs.size());
	outputs.reserve(node.outputs.size());
	for (const auto& port : node.inputs)
	{
		auto value = port->data;
		value.name = port->name;
		inputs.push_back(std::move(value));
	}
	for (const auto& port : node.outputs)
	{
		auto value = port->data;
		value.name = port->name;
		outputs.push_back(std::move(value));
	}
	auto& member = *members[index];
	std::swap(member.payload, payload);
	member.inputs.swap(inputs);
	member.outputs.swap(outputs);
}

void RenderGraphData::RegisterNodes(ResourceManager& resources)
{
	if (!members.empty()) throw std::logic_error("Graph already has node resources");
	std::vector<std::shared_ptr<RenderGraphNodeData>> snapshots(nodes.size());
	std::vector<int> created;
	std::vector<ResourceRef<RenderGraphNodeData>> registered;
	std::vector<int> ids;
	try
	{
		for (const auto& node : nodes)
		{
			auto definition = resources.Load<RenderGraphNodeData>(node->name);
			created.push_back(definition->GetObjectID());
			definition->payload = node->data.payload;
			for (const auto& input : node->inputs) definition->inputs.push_back(input->data);
			for (const auto& output : node->outputs) definition->outputs.push_back(output->data);
			registered.emplace_back(definition);
			ids.push_back(definition->GetObjectID());
		}
	}
	catch (...)
	{
		for (int id : created) resources.Remove(id);
		throw;
	}
	members.swap(registered);
	m_nodeUids.swap(ids);
	m_snapshotMembers.swap(snapshots);
	m_nextLocalUid = std::max(m_nextLocalUid, resources.NextId());
	for (auto& member : members) member->graphOwner = m_owner;
}

void RenderGraphData::AdoptNodes(ResourceManager& resources)
{
	if (!members.empty()) throw std::logic_error("Graph already belongs to a pool");
	RegisterNodes(resources);
}

std::map<int, int> RenderGraphData::ImportNodes(ResourceManager& resources)
{
	if (!members.empty()) throw std::logic_error("Imported graph already has pooled nodes");
	if (m_nodeUids.size() != nodes.size()) throw std::logic_error("Imported graph lacks node identities");
	const auto originals = m_nodeUids;
	RegisterNodes(resources);
	std::map<int, int> remap;
	for (size_t i = 0; i < originals.size(); ++i)
		remap.emplace(originals[i], m_nodeUids[i]);
	return remap;
}

int RenderGraphData::AssignLocalUid(NodeType& node)
{
	if (NodeIndex(&node) != m_nodeUids.size())
		throw std::invalid_argument("Local UID assignment requires an appended node");
	const int uid = m_nextLocalUid++;
	m_nodeUids.push_back(uid);
	return uid;
}

void RenderGraphData::SnapshotNode(NodeType& node)
{
	const auto index = NodeIndex(&node);
	if (index >= nodes.size())
		throw std::invalid_argument("Cannot snapshot node outside graph");
	auto definition = std::make_shared<RenderGraphNodeData>(node.name);
	definition->payload = node.data.payload;
	for (const auto& input : node.inputs) definition->inputs.push_back(input->data);
	for (const auto& output : node.outputs) definition->outputs.push_back(output->data);
	if (index >= m_snapshotMembers.size()) m_snapshotMembers.resize(index + 1);
	m_snapshotMembers[index] = std::move(definition);
}

const RenderGraphNodeData* RenderGraphData::Definition(int uid) const
{
	for (size_t i = 0; i < m_nodeUids.size(); ++i)
		if (m_nodeUids[i] == uid)
			return i < members.size() ? members[i].get()
			     : i < m_snapshotMembers.size() ? m_snapshotMembers[i].get() : nullptr;
	return nullptr;
}

void RenderGraphData::AddSnapshotMember(int uid, const RenderGraphNodeData& definition)
{
	if (uid <= 0 || FindNodeUid(uid)) throw std::invalid_argument("Invalid or duplicate graph-local UID");
	if (m_nodeUids.size() >= nodes.size()) throw std::logic_error("No unbound graph node");
	m_nodeUids.push_back(uid);
	m_nextLocalUid = std::max(m_nextLocalUid, uid + 1);
	auto copy = std::make_shared<RenderGraphNodeData>();
	copy->name = definition.name;
	copy->payload = definition.payload;
	copy->inputs = definition.inputs;
	copy->outputs = definition.outputs;
	m_snapshotMembers.push_back(std::move(copy));
}


void RenderGraphData::RemapMemberUids(const std::unordered_map<int, int>& remap) noexcept
{
	for (int& uid : m_nodeUids)
		if (const auto found = remap.find(uid); found != remap.end()) uid = found->second;
}

void RenderGraphData::RefreshMember(int uid)
{
	const auto* node = FindNodeUid(uid);
	if (!node) throw std::invalid_argument("Unknown graph node UID");
	const auto index = NodeIndex(node);
	if (index >= members.size()) throw std::logic_error("Graph node has no pooled definition");
	const auto& source = *members[index];
	auto* projection = nodes[index].get();
	// Reconcile by port key so unchanged socket addresses and their edges survive.
	// A removed connected port is a draft diagnostic, never silently disconnected.
	const auto reconcile = [](auto& sockets, const auto& ports, auto checkRemoval) {
		for (const auto& socket : sockets)
			if (std::ranges::none_of(ports, [&](const CPUPort& port) { return port.name == socket->name; }))
				checkRemoval(*socket);
		for (size_t i = sockets.size(); i > 0; --i)
		{
			auto& socket = sockets[i - 1];
			if (std::ranges::none_of(ports, [&](const CPUPort& port) { return port.name == socket->name; }))
			{
				sockets.erase(sockets.begin() + i - 1);
			}
		}
		for (const auto& port : ports)
		{
			auto found = std::ranges::find_if(sockets, [&](const auto& socket) { return socket->name == port.name; });
			if (found == sockets.end())
			{
				using Socket = typename std::remove_reference_t<decltype(sockets)>::value_type::element_type;
				auto added = std::make_unique<Socket>();
				added->name = added->id = port.name;
				added->data = port;
				sockets.push_back(std::move(added));
			}
			else (*found)->data = port;
		}
	};
	reconcile(projection->inputs, source.inputs, [](const auto& input) {
		if (input.IsConnected()) throw std::invalid_argument("Cannot remove a connected input port");
	});
	reconcile(projection->outputs, source.outputs, [](const auto& output) {
		if (!output.targets.empty()) throw std::invalid_argument("Cannot remove a connected output port");
	});
	projection->data.payload = source.payload;
	for (auto& socket : projection->inputs) socket->owner = projection;
	for (auto& socket : projection->outputs) socket->owner = projection;
}

int RenderGraphData::RegisterNode(ResourceManager& resources, NodeType& node)
{
	if (NodeIndex(&node) >= nodes.size()) throw std::invalid_argument("Node does not belong to graph");
	if (members.size() != nodes.size() - 1) throw std::logic_error("RegisterNode requires one new node");
	const auto index = NodeIndex(&node);
	if (index != members.size()) throw std::logic_error("RegisterNode requires appended node");
	auto definition = resources.Load<RenderGraphNodeData>(node.name);
	definition->payload = node.data.payload;
	for (const auto& input : node.inputs) definition->inputs.push_back(input->data);
	for (const auto& output : node.outputs) definition->outputs.push_back(output->data);
	members.emplace_back(definition);
	m_nodeUids.push_back(definition->GetObjectID());
	m_snapshotMembers.push_back(nullptr);
	definition->graphOwner = m_owner;
	return definition->GetObjectID();
}

int RenderGraphData::NodeUid(const NodeType& node) const
{
	for (size_t i = 0; i < nodes.size(); ++i)
		if (nodes[i].get() == &node)
			return i < m_nodeUids.size() ? m_nodeUids[i] : 0;
	return 0;
}

RenderGraphData::NodeType* RenderGraphData::FindNodeUid(int uid)
{
	return const_cast<NodeType*>(std::as_const(*this).FindNodeUid(uid));
}

const RenderGraphData::NodeType* RenderGraphData::FindNodeUid(int uid) const
{
	for (size_t i = 0; i < nodes.size() && i < m_nodeUids.size(); ++i)
		if (m_nodeUids[i] == uid) return nodes[i].get();
	return nullptr;
}

bool RenderGraphData::RemoveNode(NodeType* node)
{
	const auto index = NodeIndex(node);
	if (index >= nodes.size()) return false;
	const bool removed = GraphT::RemoveNode(node);
	if (removed && index < members.size())
	{
		members[index]->graphOwner.reset();
		members.erase(members.begin() + index);
	}
	if (removed && index < m_nodeUids.size()) m_nodeUids.erase(m_nodeUids.begin() + index);
	if (removed && index < m_snapshotMembers.size()) m_snapshotMembers.erase(m_snapshotMembers.begin() + index);
	return removed;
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
			result.problems.push_back("unsupported shader port '" + port.name + "'");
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
	if (pass.kind == "NeuralPass")
	{
		CPUPorts result;
		result.kind = pass.kind;
		const auto* manifest = CompiledNeuralManifest(pass.shader.get());
		if (!manifest || manifest->outputs.empty())
		{
			result.problems.push_back("NeuralPass requires a compiled neural shader manifest");
			return result;
		}
		return NeuralPassPorts(*manifest);
	}
	const auto* builtin = catalog.FindPassPorts(pass.kind);
	if (!builtin) throw std::invalid_argument("unknown pass kind '" + pass.kind + "'");
	if (!pass.shader) return *builtin;
	const ShaderData* shaders[] = {pass.shader.get()};
	if (pass.kind == "CustomComputePass") return ExtractPassPorts(pass.kind, shaders);
	return WithShaderPortNames(*builtin, ExtractPassPorts(pass.kind, shaders));
}

void ReconcilePassPorts(RenderGraphData& graph, RenderGraphData::NodeType& node, const CPUPorts& ports)
{
	if (!ports.problems.empty())
		throw std::invalid_argument(node.name + ": " + ports.problems.front());
	if (node.data.Kind() == "CustomComputePass" || node.data.Kind() == "NeuralPass")
	{
		const bool neural = node.data.Kind() == "NeuralPass";
		// Keep connected obsolete sockets as diagnostics, so draft interface edits
		// cannot discard user wiring and undo can restore the original contract.
		const auto findPort = [&](const auto& socket) -> const CPUPort* {
			if (const auto* named = ports.Find(socket->name, socket->data.direction);
			    named && named->type == socket->data.type
			    && (!neural || named->tag == socket->data.tag))
				return named;
			// Neural ports are dynamic names; several outputs may share one role.
			if (neural) return nullptr;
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
				socket->data = *port;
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
