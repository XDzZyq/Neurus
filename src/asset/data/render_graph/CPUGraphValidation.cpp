/**
 * @file CPUGraphValidation.cpp
 * @brief Document checks against the port source.
 */

#include "asset/data/render_graph/CPUGraphValidation.hpp"

#include "asset/data/render_graph/PassShaderCatalog.hpp"
#include "asset/data/render_graph/PassKinds.hpp"
#include "asset/data/render_graph/DataKinds.hpp"
#include "asset/data/shader/ShaderInterface.hpp"
#include "asset/data/ShaderData.hpp"

#include <glslang/SPIRV/spirv.hpp11>

#include <algorithm>
#include <array>
#include <stdexcept>
#include <set>
#include <string>
#include <vector>

namespace neurus {

namespace {

bool Matches(const CPUPort& socket, const CPUPort& port)
{
	return socket.name == port.name && socket.direction == port.direction && socket.type == port.type
	    && socket.binding == port.binding && socket.location == port.location;
}

std::vector<ShaderResource> validatedDataResources(const ShaderUnit& selected, ShaderType stage,
                                                  const PassKindInfo& kind, const IPassShaderCatalog& catalog)
{
	std::vector<ShaderResource> result;
	const auto compiled = ReflectShaderResources(selected.spv, stage);
	for (const auto& block : selected.parsed.ubuffer_list)
	{
		const auto* resource = FindDataResource(block.name);
		if (!resource)
			continue;
		if (!IsDataResourceBlock(block))
			throw std::invalid_argument(block.name + " declaration does not match its data-resource contract");
		const auto binding = static_cast<uint32_t>(block.binding);
		const ShaderResource* descriptor = nullptr;
		for (const auto& candidate : compiled.resources)
		{
			if (candidate.binding != binding)
				continue;
			if (descriptor)
				throw std::invalid_argument("duplicate compiled descriptor binding " + std::to_string(binding));
			descriptor = &candidate;
		}
		if (!descriptor)
			throw std::invalid_argument(block.name + " has no matching compiled descriptor; compile the shader first");
		const auto problem = DataResourceLayoutProblem(*resource, *descriptor);
		if (!problem.empty())
			throw std::invalid_argument(problem);
		// Every shader recipe shares the pass descriptor layout, including variants
		// whose buffers and images are managed internally rather than graph sockets.
		for (const auto& recipe : kind.shaders)
		{
			const auto baseline = catalog.ShaderFor(recipe.name);
			if (!baseline)
				continue;
			for (const auto baselineStage : {ShaderType::VERTEX, ShaderType::FRAGMENT,
			                                ShaderType::COMPUTE, ShaderType::GEOMETRY})
			{
				const auto* unit = baseline->FindStage(baselineStage);
				if (!unit)
					continue;
				const auto sameDataResource = std::ranges::any_of(unit->parsed.ubuffer_list, [&](const auto& value) {
					return value.binding == block.binding && value.name == block.name;
				});
				if (std::ranges::any_of(unit->parsed.uniform_list, [&](const auto& value) {
					return value.binding == block.binding;
				}) || std::ranges::any_of(unit->parsed.SB_list, [&](const auto& value) {
					return value.binding == block.binding;
				}) || std::ranges::any_of(unit->parsed.ubuffer_list, [&](const auto& value) {
					return value.binding == block.binding && value.name != block.name;
				}))
					throw std::invalid_argument(block.name + " collides with a pass-owned descriptor at binding "
					                            + std::to_string(binding));
				const auto resources = ReflectShaderResources(unit->spv, baselineStage);
				for (const auto& owned : resources.resources)
					if (owned.binding == binding && owned.descriptorSet == 0
					    && (!sameDataResource || owned.storage != spv::StorageClass::Uniform
					        || owned.layout != descriptor->layout))
						throw std::invalid_argument(block.name + " collides with a pass-owned descriptor at binding "
						                            + std::to_string(binding));
			}
		}
		result.push_back(*descriptor);
	}
	return result;
}

} // anonymous namespace

std::vector<CPUGraphDiagnostic> ValidateCPUGraph(const RenderGraphData& graph,
                                                 const IPortSource& ports,
                                                 const std::function<CPUPorts(const CPUNode&)>& shaderPorts)
{
	std::vector<CPUGraphDiagnostic> diagnostics;

	const auto active = graph.ActiveNodes();
	if (!graph.nodes.empty() && !graph.sceneOutputs.contains("color"))
		diagnostics.push_back({{}, "color", "scene color output is not connected"});
	for (const auto& [name, endpoint] : graph.sceneOutputs)
	{
		const CPUPort* producer = nullptr;
		for (const auto& node : graph.nodes)
			if (node->name == endpoint.node)
				for (const auto& out : node->outputs)
					if (out->name == endpoint.port)
						producer = &out->data;
		if (!producer || !producer->tag)
		{
			diagnostics.push_back({endpoint.node, name, "scene output references missing producer '" + endpoint.port + "'"});
			continue;
		}
		const auto& tag = *producer->tag;
		bool compatible = false;
		if (name == "color")
			compatible = tag.format != GraphFormat::R32Uint && tag.format != GraphFormat::None
			          && (tag.usage == GraphUsage::ColorSampled || tag.usage == GraphUsage::StorageSampled);
		else if (name == "depth")
			compatible = tag.format == GraphFormat::D32Sfloat && tag.usage == GraphUsage::DepthSampled;
		else if (name == "object_id")
			compatible = tag.format == GraphFormat::R32Uint && tag.usage == GraphUsage::ColorSampled;
		if (!compatible || tag.extent != GraphExtent::Render || tag.layers != GraphLayers::Single)
			diagnostics.push_back({endpoint.node, name, "incompatible scene output '" + endpoint.port + "'"});
	}

	std::set<std::string> names;
	for (const auto& node : graph.nodes)
	{
		if (!names.insert(node->name).second)
			diagnostics.push_back({node->name, {}, "duplicate node name"});
	}

	for (const auto& node : graph.nodes)
	{
		const bool custom = node->data.Kind() == "CustomComputePass";
		const auto* dataKind = node->data.Data() ? FindDataKind(node->data.Kind()) : nullptr;
		const CPUPorts* builtin = dataKind ? &dataKind->ports : node->data.Pass() ? ports.FindPassPorts(node->data.Kind()) : nullptr;
		if (!builtin)
		{
			diagnostics.push_back(
				{node->name, {}, "unknown pass kind '" + node->data.Kind() + "'"});
			continue;
		}

		const auto contract = shaderPorts ? shaderPorts(node->data) : EffectivePassPorts(node->data, ports);
		for (const auto& problem : contract.problems)
			diagnostics.push_back({node->name, {}, problem});
		std::set<std::string> outputs;
		for (const auto& output : node->outputs)
		{
			if (!outputs.insert(output->name).second)
				diagnostics.push_back({node->name, output->name, "duplicate output socket"});
			const auto* port = contract.Find(output->name, PortDirection::Output);
			const auto* role = custom ? port : port ? builtin->FindRole(*port) : nullptr;
			if (!role)
				diagnostics.push_back({node->name, output->name, "output port is no longer declared"});
			else if (!Matches(output->data, *port))
				diagnostics.push_back({node->name, output->name, "socket differs from declared output role"});
			if (!output->data.tag)
			{
				diagnostics.push_back({node->name, output->name, "output port has no tag"});
				continue;
			}
			const auto& tag = *output->data.tag;
			const auto expected = custom ? (port ? port->tag : std::nullopt)
			                            : role ? BuiltInOutputTag(node->data.Kind(), role->name) : std::nullopt;
			if (expected && (expected->format != tag.format || expected->usage != tag.usage ||
			    (tag.usage != GraphUsage::Logical && (expected->extent != tag.extent || expected->layers != tag.layers))))
				diagnostics.push_back({node->name, output->name, "image tag is incompatible with the pass attachment"});
		}
		for (const auto& port : contract.Outputs())
			if (!outputs.contains(port.name))
				diagnostics.push_back({node->name, port.name, "declared output port has no socket"});

		const std::vector<std::string> external = ports.ExternalInputs(node->data.Kind());
		const std::set<std::string> externalSet(external.begin(), external.end());

		std::set<std::string> inputs;
		for (const auto& input : node->inputs)
		{
			if (!inputs.insert(input->name).second)
				diagnostics.push_back({node->name, input->name, "duplicate input socket"});
			const auto* declared = contract.Find(input->name, PortDirection::Input);
			if (!declared)
				diagnostics.push_back({node->name, input->name, "input port is no longer declared"});
			else if (!Matches(input->data, *declared))
				diagnostics.push_back({node->name, input->name, "socket differs from declared input role"});
			const auto* role = declared ? builtin->FindRole(*declared) : nullptr;
			const bool externalInput = role && externalSet.contains(role->name);
			if (input->IsConnected() && externalInput)
				diagnostics.push_back({node->name, input->name, "external input cannot be connected"});
			if (input->IsConnected() && input->incoming.from->data.tag)
			{
				const auto& source = *input->incoming.from->data.tag;
				const auto& output = *input->incoming.from;
				const bool dataResource = FindDataResource(input->data.type) != nullptr;
				const auto* producerKind = output.owner->data.Data() ? FindDataKind(output.owner->data.Kind()) : nullptr;
				const auto* producerPort = producerKind ? producerKind->ports.Find(output.name, PortDirection::Output) : nullptr;
				if (dataResource && (!producerPort || !Matches(output.data, *producerPort)
				    || output.data.type != input->data.type || source.format != GraphFormat::None
				    || source.usage != GraphUsage::Logical))
					diagnostics.push_back({node->name, input->name, input->data.type + " input requires a matching data node output"});
				if (!dataResource && FindDataResource(output.data.type))
					diagnostics.push_back({node->name, input->name,
					                       output.data.type + " output cannot supply an image or shadow input"});
				if (custom && !dataResource && (source.extent != GraphExtent::Render || source.layers != GraphLayers::Single
				    || source.format == GraphFormat::D32Sfloat || source.format == GraphFormat::R32Uint
				    || (source.usage != GraphUsage::ColorSampled && source.usage != GraphUsage::StorageSampled)))
					diagnostics.push_back({node->name, input->name, "custom compute input requires a render-sized 2D color image"});
				const bool shadow = node->data.Kind() == "ShadowIntensityPass" && role
				                 && (role->name == "u_ShadowCube" || role->name == "u_SunShadowMap"
				                     || role->name == "spot_shadow");
				const bool array = input->data.type.find("Array") != std::string::npos;
				const bool uintInput = input->data.type.starts_with("usampler");
				if (!dataResource && (shadow ? source.usage != GraphUsage::Logical
				           : (source.usage == GraphUsage::Logical || array != (source.layers == GraphLayers::Lights)
				              || uintInput != (source.format == GraphFormat::R32Uint))))
					diagnostics.push_back({node->name, input->name, "incompatible producer image type"});
				if (shadow)
				{
					const auto* producerPorts = ports.FindPassPorts(output.owner->data.Kind());
					const auto* producerRole = producerPorts ? producerPorts->FindRole(output.data) : nullptr;
					const uint32_t location = role->name == "u_ShadowCube" ? 0 : role->name == "u_SunShadowMap" ? 1 : 2;
					if (output.owner->data.Kind() != "ShadowDepthPass" || !producerRole
					    || producerRole->location != location)
						diagnostics.push_back({node->name, input->name, "incompatible shadow light type"});
				}
			}
			if (active.contains(node->name) && !input->IsConnected() && !externalInput)
			{
				diagnostics.push_back({node->name, input->name,
				                       "input port is not connected and is not external"});
			}
		}

		for (const auto& port : contract.Inputs())
			if (!inputs.contains(port.name))
				diagnostics.push_back({node->name, port.name, "declared input port has no socket"});
	}

	const std::vector<RenderGraphData::NodeType*> cyclic = graph.CyclicNodes();
	if (!cyclic.empty())
	{
		std::string names;
		for (const RenderGraphData::NodeType* node : cyclic)
		{
			if (!names.empty())
				names += ", ";
			names += node->name;
		}
		diagnostics.push_back({{}, {}, "cycle detected involving: " + names});
	}

	return diagnostics;
}

void ValidatePassShader(std::string_view passKind, const ShaderData& shader, const IPassShaderCatalog& catalog)
{
	const auto* kind = FindPassKind(passKind);
	if (!kind || kind->shaders.empty())
		throw std::invalid_argument("Unknown pass shader recipe: " + std::string(passKind));
	const auto expected = catalog.ShaderFor(kind->shaders.front().name);
	if (!expected || shader.GetType() != expected->GetType() || !shader.IsValid())
		throw std::invalid_argument(std::string(passKind) + ": incompatible or uncompiled shader stages");

	const std::array<const ShaderData*, 1> selectedShaders = {&shader};
	CPUPorts selectedPorts = ExtractPassPorts(std::string(passKind), selectedShaders);
	if (!selectedPorts.problems.empty())
		throw std::invalid_argument(std::string(passKind) + ": " + selectedPorts.problems.front());
	if (passKind == "CustomComputePass")
	{
		if (shader.HasStage(ShaderType::VERTEX) || shader.HasStage(ShaderType::FRAGMENT)
		    || shader.HasStage(ShaderType::GEOMETRY))
			throw std::invalid_argument("CustomComputePass requires only a compute stage");
		const auto problem = CustomComputeShaderInterfaceProblem(shader.GetStage(ShaderType::COMPUTE));
		if (!problem.empty())
			throw std::invalid_argument("CustomComputePass: " + problem);
		return;
	}
	const std::array<const ShaderData*, 1> expectedShaders = {expected.get()};
	const CPUPorts expectedPorts = ExtractPassPorts(std::string(passKind), expectedShaders);
	if (!selectedPorts.MatchesPassRoles(expectedPorts))
		throw std::invalid_argument(std::string(passKind) + ": uploaded shader changes the built-in port contract");

	for (const auto stage : {ShaderType::VERTEX, ShaderType::FRAGMENT, ShaderType::COMPUTE})
	{
		const auto* ref = expected->FindStage(stage);
		if (!ref)
			continue;
		const auto& selected = shader.GetStage(stage);
		const auto dataResources = validatedDataResources(selected, stage, *kind, catalog);
		const auto problem = PassShaderInterfaceProblem(*ref, selected, stage, dataResources);
		if (!problem.empty())
			throw std::invalid_argument(std::string(passKind) + " " + ShaderData::TypeToString(stage) + ": " + problem);
	}
	if (shader.GetType() == ShaderType::VERTEX)
	{
		std::string error;
		if (!ValidateRenderShaderInterface(shader.GetStage(ShaderType::VERTEX).spv,
		                                  shader.GetStage(ShaderType::FRAGMENT).spv, error))
			throw std::invalid_argument(std::string(passKind) + ": " + error);
	}
}

std::vector<CPUGraphDiagnostic> ValidateCPUGraph(const RenderGraphData& graph, const IPassShaderCatalog& catalog)
{
	auto diagnostics = ValidateCPUGraph(graph, catalog.Ports());
	for (const auto& node : graph.nodes)
	{
		if (!node->data.Pass() || !node->data.Pass()->shader)
			continue;
		try
		{
			ValidatePassShader(node->data.Kind(), *node->data.Pass()->shader, catalog);
		}
		catch (const std::exception& error)
		{
			diagnostics.push_back({node->name, {}, error.what()});
		}
	}
	return diagnostics;
}

} // namespace neurus
