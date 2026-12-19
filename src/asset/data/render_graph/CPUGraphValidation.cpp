/**
 * @file CPUGraphValidation.cpp
 * @brief Document checks against the port source.
 */

#include "asset/data/render_graph/CPUGraphValidation.hpp"

#include "asset/data/render_graph/PassShaderCatalog.hpp"
#include "asset/data/render_graph/PassKinds.hpp"
#include "asset/data/render_graph/DataKinds.hpp"
#include "asset/data/NeuralManifest.hpp"
#include "asset/data/ShaderData.hpp"
#include "asset/data/shader/ShaderInterface.hpp"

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
	    && socket.binding == port.binding && socket.location == port.location
	    && socket.optional == port.optional;
}

const NeuralPortSpec* FindNeuralInputSpec(const CPUNode& node, const std::string_view name)
{
	const auto* pass = node.Pass();
	if (!pass || pass->kind != "NeuralPass") return nullptr;
	const auto* manifest = CompiledNeuralManifest(pass->shader.get());
	if (!manifest) return nullptr;
	for (const auto& spec : manifest->inputs)
		if (spec.name == name) return &spec;
	return nullptr;
}

std::string NeuralManifestProblem(const NeuralManifest& manifest)
{
	try
	{
		(void)ParseNeuralManifest(SerializeNeuralManifest(manifest));
	}
	catch (const std::exception& error)
	{
		return error.what();
	}
	return {};
}

} // anonymous namespace

std::string BuiltInStageBindingProblem(const ShaderStruct& expected, const ShaderStruct& selected)
{
	using Binding = std::pair<int, int>;
	const auto bindings = [](const ShaderStruct& stage) {
		std::multiset<Binding> result;
		for (const auto& uniform : stage.uniform_list)
			if (uniform.binding >= 0) result.emplace(uniform.binding, 0);
		for (const auto& block : stage.ubuffer_list)
			if (block.binding >= 0) result.emplace(block.binding, 1);
		for (const auto& block : stage.SB_list)
			if (block.binding >= 0) result.emplace(block.binding, 2);
		return result;
	};
	const auto actual = bindings(selected);
	for (auto it = actual.begin(); it != actual.end(); ++it)
		if (std::next(it) != actual.end() && std::next(it)->first == it->first)
			return "duplicate descriptor binding " + std::to_string(it->first);
	if (bindings(expected) != actual)
		return "descriptor bindings differ from the pass";
	return {};
}

std::vector<std::string> CPUSceneOutputProblems(const CPUPort& producer, std::string_view target)
{
	if (!producer.tag)
		return {"scene output references missing producer '" + producer.name + "'"};
	const auto& tag = *producer.tag;
	bool compatible = false;
	if (target == "color")
		compatible = tag.format != GraphFormat::R32Uint && tag.format != GraphFormat::None
		          && (tag.usage == GraphUsage::ColorSampled || tag.usage == GraphUsage::StorageSampled);
	else if (target == "depth")
		compatible = tag.format == GraphFormat::D32Sfloat && tag.usage == GraphUsage::DepthSampled;
	else if (target == "object_id")
		compatible = tag.format == GraphFormat::R32Uint && tag.usage == GraphUsage::ColorSampled;
	if (!compatible || tag.extent != GraphExtent::Render || tag.layers != GraphLayers::Single)
		return {"incompatible scene output '" + producer.name + "'"};
	return {};
}

std::vector<std::string> CPUEdgeProblems(const RenderGraphData::SocketOutT& output,
                                        const RenderGraphData::SocketInT& input, const IPortSource& ports)
{
	std::vector<std::string> problems;
	const auto& node = *input.owner;
	const bool neural = node.data.Kind() == "NeuralPass";
	const NeuralPortSpec* neuralSpec = neural ? FindNeuralInputSpec(node.data, input.data.name) : nullptr;
	const auto* builtin = node.data.Data() ? nullptr : ports.FindPassPorts(node.data.Kind());
	const auto* role = builtin ? builtin->FindRole(input.data) : nullptr;
	const auto external = ports.ExternalInputs(node.data.Kind());
	if (role && std::ranges::find(external, role->name) != external.end())
		problems.push_back("external input cannot be connected");
	if (neural && !neuralSpec)
	{
		problems.push_back("neural input '" + input.data.name + "' is not declared by the compiled manifest");
		return problems;
	}
	if (neural && input.data.type != neuralSpec->type)
		problems.push_back("neural input type does not match the manifest");
	if (!output.data.tag)
		return problems;
	const auto& source = *output.data.tag;
	const bool camera = neural ? neuralSpec->kind == NeuralPortKind::Camera : input.data.type == "CameraUBO";
	const bool shadow = node.data.Kind() == "ShadowIntensityPass" && role
	                 && (role->name == "u_ShadowCube" || role->name == "u_SunShadowMap" || role->name == "spot_shadow");
	if (camera && (!output.owner->data.Data() || output.owner->data.Kind() != "Camera" || output.data.type != "CameraUBO"
	    || source.format != GraphFormat::None || source.usage != GraphUsage::Logical))
		problems.push_back("CameraUBO input requires a Camera node output");
	if (!camera && output.data.type == "CameraUBO")
		problems.push_back("CameraUBO output cannot supply an image or shadow input");
	// Data nodes expose resolver-backed descriptors tagged Logical rather than
	// graph-allocated images. Their port type must match the consumer input
	// exactly, and consumers that require a physical image must reject them.
	if (!camera && output.owner->data.Data())
	{
		if (neural)
		{
			if (neuralSpec->kind == NeuralPortKind::Buffer)
			{
				if (output.data.type != neuralSpec->type)
					problems.push_back("neural input requires a data node output of matching type");
			}
			else if (neuralSpec->kind == NeuralPortKind::Image)
			{
				problems.push_back("neural input requires a pass-produced physical image");
			}
			return problems;
		}
		if (output.data.type != "CameraUBO" && output.data.type != input.data.type)
		{
			problems.push_back("data output cannot supply input type '" + input.data.type + "'");
			return problems;
		}
		if (node.data.Kind() == "CustomComputePass")
			problems.push_back("custom compute input requires a render-sized 2D color image");
		if (shadow)
			problems.push_back("incompatible shadow light type");
		return problems;
	}
	if (!camera && IsBufferPortType(input.data.type))
	{
		problems.push_back(neural ? "neural input requires a data node buffer output"
		                          : "buffer input requires a data node output");
		return problems;
	}
	if (node.data.Kind() == "CustomComputePass" && !camera
	    && (source.extent != GraphExtent::Render || source.layers != GraphLayers::Single
	        || source.format == GraphFormat::D32Sfloat || source.format == GraphFormat::R32Uint
	        || (source.usage != GraphUsage::ColorSampled && source.usage != GraphUsage::StorageSampled)))
		problems.push_back("custom compute input requires a render-sized 2D color image");
	if (neural && neuralSpec->kind == NeuralPortKind::Image)
	{
		const bool depth = neuralSpec->format == GraphFormat::D32Sfloat;
		const auto formatInfo = QueryNeuralFormat(neuralSpec->format);
		const bool explicitUsage = neuralSpec->usage != GraphUsage::Logical
		    && (!formatInfo || neuralSpec->usage != formatInfo->defaultUsage);
		const bool usageOk = explicitUsage
		    ? source.usage == neuralSpec->usage
		    : depth ? source.usage == GraphUsage::DepthSampled
		            : (source.usage == GraphUsage::ColorSampled
		               || source.usage == GraphUsage::StorageSampled);
		if (source.format != neuralSpec->format || source.extent != GraphExtent::Render
		    || source.layers != GraphLayers::Single)
			problems.push_back("neural input requires a render-sized single-layer image matching the manifest format");
		if (!usageOk)
			problems.push_back("neural input requires a compatible image usage");
		const bool sourceUint = neuralSpec->format == GraphFormat::R32Uint;
		if (input.data.type != neuralSpec->type
		    || input.data.type.starts_with("usampler") != sourceUint)
			problems.push_back("neural input requires a matching sampler type");
		return problems;
	}
	const bool array = input.data.type.find("Array") != std::string::npos;
	const bool uintInput = input.data.type.starts_with("usampler");
	if (!camera && (shadow ? source.usage != GraphUsage::Logical
	           : (source.usage == GraphUsage::Logical || array != (source.layers == GraphLayers::Lights)
	              || uintInput != (source.format == GraphFormat::R32Uint))))
		problems.push_back("incompatible producer image type");
	if (shadow)
	{
		const auto* producerPorts = ports.FindPassPorts(output.owner->data.Kind());
		const auto* producerRole = producerPorts ? producerPorts->FindRole(output.data) : nullptr;
		const uint32_t location = role->name == "u_ShadowCube" ? 0 : role->name == "u_SunShadowMap" ? 1 : 2;
		if (output.owner->data.Kind() != "ShadowDepthPass" || !producerRole || producerRole->location != location)
			problems.push_back("incompatible shadow light type");
	}
	return problems;
}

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
		for (const auto& problem : CPUSceneOutputProblems(*producer, name))
			diagnostics.push_back({endpoint.node, name, problem});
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
		const bool neural = node->data.Kind() == "NeuralPass";
		const bool dynamic = custom || neural;
		const auto* dataKind = node->data.Data() ? FindDataKind(node->data.Kind()) : nullptr;
		const CPUPorts* builtin = dataKind ? &dataKind->ports
		    : node->data.Pass() && !neural ? ports.FindPassPorts(node->data.Kind()) : nullptr;
		if (!builtin && !neural)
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
			const auto* role = dynamic ? port : port ? builtin->FindRole(*port) : nullptr;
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
			const auto expected = dynamic ? (port ? port->tag : std::nullopt)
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
			const auto* role = declared && !dynamic && builtin ? builtin->FindRole(*declared) : nullptr;
			const bool externalInput = role && externalSet.contains(role->name);
			if (input->IsConnected())
				for (const auto& problem : CPUEdgeProblems(*input->incoming.from, *input, ports))
					diagnostics.push_back({node->name, input->name, problem});
			if (active.contains(node->name) && !input->IsConnected() && !externalInput
			    && !input->data.optional)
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
	if (passKind == "NeuralPass")
	{
		const auto* manifest = CompiledNeuralManifest(shader);
		if (shader.GetType() != ShaderType::NEURAL || !shader.IsValid() || !manifest)
			throw std::invalid_argument("NeuralPass requires a compiled neural shader manifest");
		if (const auto problem = NeuralManifestProblem(*manifest); !problem.empty())
			throw std::invalid_argument("NeuralPass: invalid neural manifest: " + problem);
		return;
	}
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
	if (!selectedPorts.SameRoles(expectedPorts))
		throw std::invalid_argument(std::string(passKind) + ": uploaded shader changes the built-in port contract");

	for (const auto stage : {ShaderType::VERTEX, ShaderType::FRAGMENT, ShaderType::COMPUTE})
	{
		const auto* ref = expected->FindStage(stage);
		if (!ref)
			continue;
		const auto& selected = shader.GetStage(stage);
		if (const auto bindingProblem = BuiltInStageBindingProblem(ref->parsed, selected.parsed); !bindingProblem.empty())
			throw std::invalid_argument(std::string(passKind) + " " + ShaderData::TypeToString(stage) + ": " + bindingProblem);
		const auto problem = PassShaderInterfaceProblem(*ref, selected, stage);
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
