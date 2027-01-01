/**
 * @file test_pass_ports.cpp
 * @brief Port extraction from the real pass shaders.
 */

#include <gtest/gtest.h>

#include "asset/ResourceManager.hpp"
#include "asset/data/NeuralManifest.hpp"
#include "asset/data/RenderGraphData.hpp"
#include "asset/data/RenderGraphNodeData.hpp"
#include "asset/data/render_graph/CPUPorts.hpp"
#include "asset/data/render_graph/DataKinds.hpp"
#include "asset/data/render_graph/PassKinds.hpp"
#include "asset/data/render_graph/CPUGraphValidation.hpp"
#include "asset/data/render_graph/PortSource.hpp"
#include "asset/data/shader/ShaderInterface.hpp"
#include "shader/BuiltInRenderData.hpp"
#include "shader/ComputeShader.hpp"
#include "shader/NeuralShader.hpp"
#include "shader/RenderShader.hpp"
#include "shader/ShaderLibrary.hpp"

#include <cereal/archives/json.hpp>

#include <algorithm>
#include <array>
#include <memory>
#include <optional>
#include <sstream>
#include <utility>

namespace {

std::unique_ptr<neurus::RenderShader> LoadRender(const char* name,
                                                 const char* vert,
                                                 const char* frag)
{
	auto shader = neurus::ShaderLibrary::LoadRenderShader(name, vert, frag);
	EXPECT_NE(shader, nullptr) << name;
	return shader;
}

std::unique_ptr<neurus::ComputeShader> LoadCompute(const char* name, const char* path)
{
	auto shader = neurus::ShaderLibrary::LoadComputeShader(name, path);
	EXPECT_NE(shader, nullptr) << name;
	return shader;
}

class EmptyPortSource final : public neurus::IPortSource
{
public:
	const neurus::CPUPorts* FindPassPorts(std::string_view) const override { return nullptr; }
};

constexpr char kEdgeMatrixManifest[] = R"({
	"inputs": [
		{"kind": "image", "name": "in_rgba16f", "type": "sampler2D", "model_dtype": "float16",
		 "storage_dtype": "float16", "shape": ["H", "W", 4], "format": "rgba16f",
		 "usage": "storage_sampled"},
		{"kind": "image", "name": "in_explicit_color", "type": "sampler2D", "model_dtype": "float16",
		 "storage_dtype": "float16", "shape": ["H", "W", 4], "format": "rgba16f",
		 "usage": "color_sampled"},
		{"kind": "image", "name": "in_rgba8", "type": "sampler2D", "model_dtype": "float16",
		 "storage_dtype": "uint8", "shape": ["H", "W", 4], "format": "rgba8unorm",
		 "usage": "storage_sampled"},
		{"kind": "image", "name": "in_srgb8", "type": "sampler2D", "model_dtype": "float16",
		 "storage_dtype": "uint8", "shape": ["H", "W", 4], "format": "rgba8srgb",
		 "usage": "color_sampled"},
		{"kind": "image", "name": "in_r8", "type": "sampler2D", "model_dtype": "float16",
		 "storage_dtype": "uint8", "shape": ["H", "W", 1], "format": "r8unorm",
		 "usage": "storage_sampled"},
		{"kind": "image", "name": "in_r32uint", "type": "usampler2D", "model_dtype": "int32",
		 "storage_dtype": "uint32", "shape": ["H", "W", 1], "format": "r32uint",
		 "usage": "storage_sampled"},
		{"kind": "image", "name": "in_r32sfloat", "type": "sampler2D", "model_dtype": "float32",
		 "storage_dtype": "float32", "shape": ["H", "W", 1], "format": "r32sfloat",
		 "usage": "storage_sampled"},
		{"kind": "image", "name": "in_depth", "type": "sampler2D", "model_dtype": "float32",
		 "storage_dtype": "float32", "shape": ["H", "W", 1], "format": "d32sfloat",
		 "usage": "depth_sampled"},
		{"kind": "camera", "name": "view", "type": "CameraUBO"},
		{"kind": "buffer", "name": "lights", "type": "StorageBuffer", "dtype": "float32",
		 "shape": ["N", 12]},
		{"kind": "buffer", "name": "params", "type": "UniformBuffer", "dtype": "float32",
		 "shape": ["N", 4]}
	],
	"outputs": [
		{"kind": "image", "name": "mainOut", "type": "image2D", "model_dtype": "float16",
		 "storage_dtype": "float16", "shape": ["H", "W", 4], "format": "rgba16f",
		 "usage": "storage_sampled"}
	]
})";

bool HasDiagnostic(const std::vector<neurus::CPUGraphDiagnostic>& diagnostics,
                   const std::string& node, const std::string& port, const std::string& fragment)
{
	return std::any_of(diagnostics.begin(), diagnostics.end(),
		[&](const neurus::CPUGraphDiagnostic& diagnostic) {
			return diagnostic.node == node && diagnostic.port == port
			    && diagnostic.message.find(fragment) != std::string::npos;
		});
}

} // anonymous namespace

TEST(CPUPorts, TypePredicates)
{
	EXPECT_TRUE(neurus::IsSamplerPortType("sampler2D"));
	EXPECT_TRUE(neurus::IsSamplerPortType("sampler2DArray"));
	EXPECT_TRUE(neurus::IsSamplerPortType("samplerCube"));
	EXPECT_TRUE(neurus::IsSamplerPortType("usampler2D"));
	EXPECT_TRUE(neurus::IsSamplerPortType("isampler2D"));
	EXPECT_FALSE(neurus::IsSamplerPortType("image2D"));

	EXPECT_TRUE(neurus::IsStorageImagePortType("image2D"));
	EXPECT_TRUE(neurus::IsStorageImagePortType("image2DArray"));
	EXPECT_FALSE(neurus::IsStorageImagePortType("sampler2D"));
}

TEST(CPUPorts, GeometryOutputs)
{
	auto shader = LoadRender("GeometryPass",
	                         "res/shaders/render/gbuffer.vert.glsl",
	                         "res/shaders/render/gbuffer.frag.glsl");
	ASSERT_TRUE(shader);

	const std::array<const neurus::ShaderData*, 1> shaders = {shader.get()};
	const neurus::CPUPorts ports = neurus::ExtractPassPorts("GeometryPass", shaders);

	EXPECT_TRUE(ports.problems.empty());
	const auto outputs = ports.Outputs();
	ASSERT_EQ(outputs.size(), 7u);

	const std::vector<std::string> names = {
		"gPosition", "gNormal", "gAlbedo", "gMetallicRoughness", "gObjectID", "gEmissionColor", "gEmissionStrength",
	};
	for (size_t i = 0; i < names.size(); ++i)
	{
		EXPECT_EQ(outputs[i].name, names[i]);
		EXPECT_EQ(outputs[i].location, static_cast<uint32_t>(i));
	}
	EXPECT_EQ(outputs[4].type, "uint");
	EXPECT_EQ(outputs[5].type, "vec3");
	EXPECT_EQ(outputs[6].type, "float");
	ASSERT_EQ(ports.Inputs().size(), 1u);
	EXPECT_EQ(ports.Inputs()[0].name, "camera");
	EXPECT_EQ(ports.Inputs()[0].type, "CameraUBO");
	EXPECT_EQ(ports.Inputs()[0].binding, 0u);
}

TEST(CPUPorts, GeometryDeclaredDepth)
{
	auto shader = LoadRender("GeometryPass",
	                         "res/shaders/render/gbuffer.vert.glsl",
	                         "res/shaders/render/gbuffer.frag.glsl");
	ASSERT_TRUE(shader);

	const std::array<const neurus::ShaderData*, 1> shaders = {shader.get()};
	const std::array<neurus::CPUPort, 1> declared = {
		neurus::CPUPort{"depth", neurus::PortDirection::Output, "d32_sfloat", 0, 0},
	};
	const neurus::CPUPorts ports =
		neurus::ExtractPassPorts("GeometryPass", shaders, declared);

	EXPECT_TRUE(ports.problems.empty());
	ASSERT_EQ(ports.Outputs().size(), 8u);

	const neurus::CPUPort* depth =
		ports.Find("depth", neurus::PortDirection::Output);
	ASSERT_NE(depth, nullptr);
	EXPECT_EQ(depth->type, "d32_sfloat");
}

TEST(CPUPorts, SsaoPorts)
{
	auto shader = LoadCompute("ssao", "res/shaders/compute/ssao.comp.glsl");
	ASSERT_TRUE(shader);

	const std::array<const neurus::ShaderData*, 1> shaders = {shader.get()};
	const neurus::CPUPorts ports = neurus::ExtractPassPorts("SSAOPass", shaders);

	EXPECT_TRUE(ports.problems.empty());
	const auto inputs = ports.Inputs();
	ASSERT_EQ(inputs.size(), 3u);
	EXPECT_EQ(inputs[0].name, "gPosition");
	EXPECT_EQ(inputs[0].binding, 0u);
	EXPECT_EQ(inputs[1].name, "gNormal");
	EXPECT_EQ(inputs[2].name, "gAlpha");

	const auto outputs = ports.Outputs();
	ASSERT_EQ(outputs.size(), 1u);
	EXPECT_EQ(outputs[0].name, "outputSSAO");
	EXPECT_EQ(outputs[0].binding, 3u);
	EXPECT_EQ(outputs[0].type, "image2D");

	EXPECT_EQ(ports.Find("SSAOParams", neurus::PortDirection::Input), nullptr);
	EXPECT_EQ(ports.Find("NoiseBuffer", neurus::PortDirection::Input), nullptr);
}

TEST(CPUPorts, LightingPorts)
{
	auto shader = LoadCompute("lighting", "res/shaders/compute/pbr_lighting.comp.glsl");
	ASSERT_TRUE(shader);

	const std::array<const neurus::ShaderData*, 1> shaders = {shader.get()};
	const neurus::CPUPorts extracted = neurus::ExtractPassPorts("LightingPass", shaders);
	EXPECT_TRUE(extracted.problems.empty());
	ASSERT_EQ(extracted.Inputs().size(), 10u);
	ASSERT_EQ(extracted.Outputs().size(), 1u);

	const neurus::CPUPorts ports = [&] {
		neurus::CPUPorts result = extracted;
		neurus::AddDeclaredPassPorts(result, *neurus::FindPassKind("LightingPass"));
		return result;
	}();
	EXPECT_TRUE(ports.problems.empty());
	ASSERT_EQ(ports.Inputs().size(), 14u);
	ASSERT_EQ(ports.Outputs().size(), 1u);

	EXPECT_EQ(ports.Find("gPosition", neurus::PortDirection::Input)->binding, 0u);
	EXPECT_EQ(ports.Find("gNormal", neurus::PortDirection::Input)->binding, 1u);
	EXPECT_EQ(ports.Find("gAlbedo", neurus::PortDirection::Input)->binding, 2u);
	EXPECT_EQ(ports.Find("gMetallicRoughness", neurus::PortDirection::Input)->binding, 3u);
	EXPECT_EQ(ports.Find("U_AO", neurus::PortDirection::Input)->binding, 7u);
	EXPECT_EQ(ports.Find("U_Irradiance", neurus::PortDirection::Input)->binding, 8u);
	EXPECT_EQ(ports.Find("U_Prefiltered", neurus::PortDirection::Input)->binding, 9u);
	EXPECT_EQ(ports.Find("U_ShadowArray", neurus::PortDirection::Input)->binding, 10u);
	EXPECT_EQ(ports.Find("U_ShadowArray", neurus::PortDirection::Input)->type,
	          "sampler2DArray");
	EXPECT_EQ(ports.Find("outputImage", neurus::PortDirection::Output)->binding, 4u);

	for (const auto& [name, binding] : {
		std::pair{"LightBuffer", 5u}, std::pair{"SunLightBuffer", 6u},
		std::pair{"SpotLightBuffer", 11u}, std::pair{"AreaLightBuffer", 12u}})
	{
		const auto* buffer = ports.Find(name, neurus::PortDirection::Input);
		ASSERT_NE(buffer, nullptr) << name;
		EXPECT_EQ(buffer->type, "StorageBuffer");
		EXPECT_EQ(buffer->binding, binding);
		EXPECT_TRUE(buffer->optional);
	}
	EXPECT_EQ(ports.Find("U_LTC1", neurus::PortDirection::Input)->binding, 13u);
	EXPECT_EQ(ports.Find("U_LTC2", neurus::PortDirection::Input)->binding, 14u);
}

TEST(CPUPorts, PostProcessingPorts)
{
	struct Case
	{
		const char* pass;
		const char* shader;
		const char* path;
		const char* input;
		const char* output;
	};
	constexpr Case cases[] = {
		{"ComposePass", "compose", "res/shaders/compute/compose.comp.glsl", "gHDRColor", "outputComposed"},
		{"FXAAPass", "fxaa", "res/shaders/compute/fxaa.comp.glsl", "gInput", "outputFXAA"},
	};
	for (const auto& entry : cases)
	{
		SCOPED_TRACE(entry.pass);
		auto shader = LoadCompute(entry.shader, entry.path);
		ASSERT_TRUE(shader);
		const std::array<const neurus::ShaderData*, 1> shaders = {shader.get()};
		const auto ports = neurus::ExtractPassPorts(entry.pass, shaders);
		EXPECT_TRUE(ports.problems.empty());
		ASSERT_EQ(ports.Inputs().size(), std::string(entry.pass) == "ComposePass" ? 3u : 1u);
		ASSERT_EQ(ports.Outputs().size(), 1u);
		EXPECT_EQ(ports.Inputs()[0].name, entry.input);
		EXPECT_EQ(ports.Inputs()[0].binding, 0u);
		EXPECT_EQ(ports.Outputs()[0].name, entry.output);
		EXPECT_EQ(ports.Outputs()[0].binding, 1u);
	}
}

TEST(CPUPorts, ShadowIntensityMergesBothShaders)
{
	auto point = LoadCompute("shadow_eval", "res/shaders/compute/shadow_eval.comp.glsl");
	auto sun = LoadCompute("sun_shadow_eval", "res/shaders/compute/sun_shadow_eval.comp.glsl");
	ASSERT_TRUE(point);
	ASSERT_TRUE(sun);

	const std::array<const neurus::ShaderData*, 2> shaders = {point.get(), sun.get()};
	const neurus::CPUPorts ports = neurus::ExtractPassPorts("ShadowIntensityPass", shaders);

	EXPECT_TRUE(ports.problems.empty());
	ASSERT_EQ(ports.Inputs().size(), 3u);
	ASSERT_EQ(ports.Outputs().size(), 1u);

	EXPECT_EQ(ports.Find("gPosition", neurus::PortDirection::Input)->binding, 0u);
	EXPECT_EQ(ports.Find("u_ShadowCube", neurus::PortDirection::Input)->binding, 1u);
	EXPECT_EQ(ports.Find("u_SunShadowMap", neurus::PortDirection::Input)->binding, 1u);
	EXPECT_EQ(ports.Find("outputShadow", neurus::PortDirection::Output)->binding, 2u);
	EXPECT_EQ(ports.Find("outputShadow", neurus::PortDirection::Output)->type,
	          "image2DArray");
}

TEST(CPUPorts, ConflictingBindingIsReported)
{
	neurus::ComputeShader first("first");
	first.GetStage(neurus::ShaderType::COMPUTE).parsed.SetUni(
		neurus::ParaType::CUSTOM, 1, "a", 0, "", "sampler2D", "");

	neurus::ComputeShader second("second");
	second.GetStage(neurus::ShaderType::COMPUTE).parsed.SetUni(
		neurus::ParaType::CUSTOM, 1, "a", 1, "", "sampler2D", "");

	const std::array<const neurus::ShaderData*, 2> shaders = {&first, &second};
	const neurus::CPUPorts ports = neurus::ExtractPassPorts("ConflictPass", shaders);

	EXPECT_EQ(ports.ports.size(), 1u);
	ASSERT_EQ(ports.problems.size(), 1u);
	EXPECT_NE(ports.problems[0].find("a"), std::string::npos);
}

TEST(CPUPorts, CustomComputeIdentityHasTypedImageContract)
{
	neurus::BuiltInRenderData defaults;
	const auto shader = defaults.ShaderFor("custom_compute");
	ASSERT_TRUE(shader);
	EXPECT_EQ(defaults.Graph()->nodes.size(), 11u);
	const auto* ports = defaults.Ports().FindPassPorts("CustomComputePass");
	ASSERT_NE(ports, nullptr);
	ASSERT_EQ(ports->Inputs().size(), 1u);
	ASSERT_EQ(ports->Outputs().size(), 1u);
	EXPECT_EQ(ports->Inputs()[0].name, "inputImage");
	EXPECT_EQ(ports->Outputs()[0].name, "outputImage");
	EXPECT_EQ(ports->Outputs()[0].tag, neurus::CustomComputeOutputTag("rgba16f"));
	EXPECT_NO_THROW(neurus::ValidatePassShader("CustomComputePass", *shader, defaults));
	EXPECT_FALSE(neurus::CustomComputeOutputTag("rgba32f"));
	EXPECT_FALSE(neurus::CustomComputeOutputTag("r8"));
}

TEST(CPUPorts, CustomComputeSupportsAdditionalImageBindingsAndLocalSize)
{
	neurus::BuiltInRenderData defaults;
	neurus::ComputeShader shader("custom");
	auto& unit = shader.GetStage(neurus::ShaderType::COMPUTE);
	unit.code = R"(#version 450
layout(local_size_x = 8, local_size_y = 4, local_size_z = 1) in;
layout(binding = 2) uniform sampler2D firstImage;
layout(binding = 4) uniform sampler2D secondImage;
layout(rgba16f, binding = 7) uniform writeonly image2D firstOutput;
layout(rgba8, binding = 8) uniform writeonly image2D secondOutput;
void main()
{
	ivec2 pixel = ivec2(gl_GlobalInvocationID.xy);
	if (any(greaterThanEqual(pixel, imageSize(firstOutput)))) return;
	vec4 color = texelFetch(firstImage, pixel, 0) + texelFetch(secondImage, pixel, 0);
	imageStore(firstOutput, pixel, color);
	imageStore(secondOutput, pixel, color);
})";
	ASSERT_NO_THROW(neurus::ShaderLibrary::CompileEditedUnit(unit, neurus::ShaderType::COMPUTE, "custom", false));
	const neurus::ShaderData* shaders[] = {&shader};
	const auto ports = neurus::ExtractPassPorts("CustomComputePass", shaders);
	EXPECT_TRUE(ports.problems.empty());
	EXPECT_EQ(ports.Inputs().size(), 2u);
	ASSERT_EQ(ports.Outputs().size(), 2u);
	EXPECT_EQ(ports.Outputs()[1].tag, neurus::CustomComputeOutputTag("rgba8"));
	EXPECT_NO_THROW(neurus::ValidatePassShader("CustomComputePass", shader, defaults));
}

TEST(CPUPorts, CustomComputeRejectsUnsupportedDescriptorsAndStaleCompiledInterface)
{
	neurus::BuiltInRenderData defaults;
	auto shader = defaults.CreatePassShader("CustomComputePass", "custom");
	auto& unit = shader->GetStage(neurus::ShaderType::COMPUTE);
	const auto original = unit;
	const auto rejected = [&] {
		EXPECT_THROW(neurus::ValidatePassShader("CustomComputePass", *shader, defaults), std::invalid_argument);
		unit = original;
	};
	unit.parsed.uniform_list[1].qualifiers.clear();
	rejected();
	unit.parsed.uniform_list[1].imageFormat = "rgba8";
	rejected();
	unit.parsed.uniform_list[0].binding = 3;
	rejected();
	unit.parsed.uniform_list[0].count = 2;
	rejected();
	unit.parsed.local_size_x = 8;
	rejected();
	unit.parsed.uniform_list[1].binding = 0;
	rejected();
	unit.parsed.push_constants.push_back({"value", 0, 4, "float"});
	rejected();
	const auto at = unit.code.find("binding = 0");
	ASSERT_NE(at, std::string::npos);
	unit.code.replace(at, std::string("binding = 0").size(), "set = 1, binding = 0");
	ASSERT_NO_THROW(neurus::ShaderLibrary::CompileEditedUnit(unit, neurus::ShaderType::COMPUTE, "set one", false));
	rejected();
}

TEST(CPUPorts, CustomComputeRejectsAddedUncompiledImageBindings)
{
	neurus::BuiltInRenderData defaults;
	auto shader = defaults.CreatePassShader("CustomComputePass", "custom");
	auto& unit = shader->GetStage(neurus::ShaderType::COMPUTE);
	const auto original = unit;
	ASSERT_EQ(original.parsed.uniform_list.size(), 2u);
	for (const auto& declaration : original.parsed.uniform_list)
	{
		SCOPED_TRACE(declaration.name);
		auto added = declaration;
		added.name = "uncompiledImage";
		added.binding = 7;
		unit.parsed.uniform_list.push_back(added);
		const neurus::ShaderData* shaders[] = {shader.get()};
		EXPECT_TRUE(neurus::ExtractPassPorts("CustomComputePass", shaders).problems.empty());
		EXPECT_EQ(unit.spv, original.spv);
		EXPECT_THROW(neurus::ValidatePassShader("CustomComputePass", *shader, defaults), std::invalid_argument);
		unit = original;
	}
	// Names are editable labels; descriptor identity is the binding and image contract.
	unit.parsed.uniform_list[0].name = "renamedInput";
	EXPECT_NO_THROW(neurus::ValidatePassShader("CustomComputePass", *shader, defaults));
}

TEST(CPUPorts, CustomComputeCameraRequiresExactCPUAndCompiledLayout)
{
	neurus::BuiltInRenderData defaults;
	auto shader = defaults.CreatePassShader("CustomComputePass", "camera compute");
	auto& unit = shader->GetStage(neurus::ShaderType::COMPUTE);
	const auto source = unit.code;
	const auto compileBlock = [&](const std::string& declaration) {
		unit.code = source;
		unit.code.insert(unit.code.find("void main"), declaration + "\n");
		neurus::ShaderLibrary::CompileEditedUnit(unit, neurus::ShaderType::COMPUTE, "camera compute", false);
	};
	const std::string camera = "layout(std140, binding=7) uniform CameraUBO { mat4 viewProj; mat4 view; } camera;";
	ASSERT_NO_THROW(compileBlock(camera));
	const neurus::ShaderData* shaders[] = {shader.get()};
	const auto ports = neurus::ExtractPassPorts("CustomComputePass", shaders);
	EXPECT_TRUE(ports.problems.empty());
	EXPECT_EQ(ports.Inputs().size(), 2u);
	const auto* cameraInput = ports.Find("camera", neurus::PortDirection::Input);
	ASSERT_NE(cameraInput, nullptr);
	EXPECT_EQ(cameraInput->type, "CameraUBO");
	EXPECT_EQ(cameraInput->binding, 7u);
	EXPECT_EQ(ports.Outputs().size(), 1u);
	EXPECT_NO_THROW(neurus::ValidatePassShader("CustomComputePass", *shader, defaults));
	const auto valid = unit;
	unit.parsed.ubuffer_list[0].binding = 8;
	EXPECT_THROW(neurus::ValidatePassShader("CustomComputePass", *shader, defaults), std::invalid_argument);
	unit = valid;
	unit.parsed.ubuffer_list[0].binding = 0;
	EXPECT_FALSE(neurus::ExtractPassPorts("CustomComputePass", shaders).problems.empty());

	for (const auto& declaration : {
		"layout(std140, binding=7) uniform Other { mat4 viewProj; mat4 view; } camera;",
		"layout(std140, binding=7) uniform CameraUBO { mat4 viewProj; vec4 view; } camera;",
		"layout(std140, row_major, binding=7) uniform CameraUBO { mat4 viewProj; mat4 view; } camera;",
		"layout(std140, binding=7) uniform CameraUBO { mat4 viewProj; layout(offset=80) mat4 view; } camera;",
		"layout(std140, set=1, binding=7) uniform CameraUBO { mat4 viewProj; mat4 view; } camera;",
		"layout(std140, binding=7) uniform CameraUBO { mat4 viewProj; mat4 view; } camera[2];"})
	{
		SCOPED_TRACE(declaration);
		ASSERT_NO_THROW(compileBlock(declaration));
		EXPECT_THROW(neurus::ValidatePassShader("CustomComputePass", *shader, defaults), std::invalid_argument);
	}
}

TEST(CPUPorts, NeuralPassPortsComeFromCompiledManifestOnly)
{
	neurus::BuiltInRenderData defaults;
	EXPECT_EQ(defaults.Ports().FindPassPorts("NeuralPass"), nullptr);
	const auto* neuralKind = neurus::FindPassKind("NeuralPass");
	ASSERT_NE(neuralKind, nullptr);
	EXPECT_TRUE(neuralKind->shaders.empty());
	EXPECT_TRUE(neuralKind->declaredPorts.empty());
	EXPECT_TRUE(neuralKind->externalInputs.empty());
	EXPECT_TRUE(neuralKind->optionalBindings.empty());

	const EmptyPortSource catalog;
	neurus::CPUNode node = neurus::CPUNode::ForKind("NeuralPass");
	const auto missing = neurus::EffectivePassPorts(node, catalog);
	EXPECT_EQ(missing.kind, "NeuralPass");
	EXPECT_FALSE(missing.problems.empty());
	EXPECT_TRUE(missing.ports.empty());

	neurus::ResourceManager resources;
	auto shader = resources.Load<neurus::NeuralShader>("neural", "class NeuralPass:\n    pass\n");
	node.Pass()->shader = shader;
	EXPECT_FALSE(neurus::EffectivePassPorts(node, catalog).problems.empty());

	shader->GetStage(neurus::ShaderType::NEURAL).m_compiledCode = "legacy compiled source";
	EXPECT_FALSE(neurus::EffectivePassPorts(node, catalog).problems.empty());

	const auto manifest = neurus::ParseNeuralManifest(R"({
		"inputs": [
			{"kind": "image", "name": "albedo", "type": "sampler2D", "model_dtype": "float16",
			 "storage_dtype": "float16", "shape": ["H", "W", 4], "format": "rgba16f",
			 "usage": "storage_sampled"},
			{"kind": "camera", "name": "view", "type": "CameraUBO"},
			{"kind": "buffer", "name": "lights", "type": "StorageBuffer", "dtype": "float32",
			 "shape": ["N", 12]},
			{"kind": "buffer", "name": "params", "type": "UniformBuffer", "dtype": "float32",
			 "shape": ["N", 4]}
		],
		"outputs": [
			{"kind": "image", "name": "colorOut", "type": "image2D", "model_dtype": "float16",
			 "storage_dtype": "float16", "shape": ["H", "W", 4], "format": "rgba16f",
			 "usage": "storage_sampled"},
			{"kind": "image", "name": "secondaryOut", "type": "image2D", "model_dtype": "float32",
			 "storage_dtype": "float16", "shape": ["H", "W", 4], "format": "rgba16f",
			 "usage": "storage_sampled"}
		]
	})");
	shader->SetCompiledProgram("class NeuralPass:\n    pass\n", manifest);
	const auto ports = neurus::EffectivePassPorts(node, catalog);
	EXPECT_TRUE(ports.problems.empty());
	EXPECT_EQ(ports.kind, "NeuralPass");
	const auto expected = neurus::NeuralPassPorts(manifest);
	EXPECT_EQ(ports.ports, expected.ports);
	ASSERT_EQ(ports.Inputs().size(), 4u);
	ASSERT_EQ(ports.Outputs().size(), 2u);
	EXPECT_EQ(ports.Inputs()[1].type, "CameraUBO");
	EXPECT_FALSE(ports.Inputs()[1].optional);
	EXPECT_EQ(ports.Outputs()[0].name, "colorOut");
	EXPECT_EQ(ports.Outputs()[1].name, "secondaryOut");
	EXPECT_EQ(ports.Outputs()[0].tag, ports.Outputs()[1].tag);
	EXPECT_EQ(ports.Outputs()[0].tag,
	          (neurus::GraphOutputTag{neurus::GraphFormat::Rgba16f,
	                                  neurus::GraphUsage::StorageSampled,
	                                  neurus::GraphExtent::Render,
	                                  neurus::GraphLayers::Single}));

	const auto compute = resources.Load<neurus::ComputeShader>("compute");
	node.Pass()->shader = compute;
	EXPECT_FALSE(neurus::EffectivePassPorts(node, catalog).problems.empty());
}

TEST(CPUPorts, OptionalMismatchIsReported)
{
	neurus::CPUPorts ports;
	ports.Add({"camera", neurus::PortDirection::Input, "CameraUBO", 0, 0, std::nullopt, true});
	ports.Add({"camera", neurus::PortDirection::Input, "CameraUBO", 0, 0, std::nullopt, false});
	ASSERT_EQ(ports.ports.size(), 1u);
	ASSERT_EQ(ports.problems.size(), 1u);
	EXPECT_TRUE(ports.ports[0].optional);
}

TEST(CPUPorts, NeuralPassEdgeCompatibilityMatrix)
{
	const auto manifest = neurus::ParseNeuralManifest(kEdgeMatrixManifest);
	neurus::ResourceManager resources;
	auto shader = resources.Load<neurus::NeuralShader>("neural", "class NeuralPass:\n    pass\n");
	shader->SetCompiledProgram("class NeuralPass:\n    pass\n", manifest);
	const EmptyPortSource catalog;

	neurus::RenderGraphData graph;
	auto* neural = graph.AddNode("neural", neurus::CPUNode{neurus::PassNode{"NeuralPass", shader}});
	neurus::ReconcilePassPorts(graph, *neural, neurus::EffectivePassPorts(neural->data, catalog));
	ASSERT_EQ(neural->inputs.size(), 11u);
	ASSERT_EQ(neural->outputs.size(), 1u);

	int producerIndex = 0;
	const auto addPassOutput = [&](const std::string& portName, std::string type,
	                               neurus::GraphOutputTag tag) -> neurus::RenderGraphData::SocketOutT* {
		auto* node = graph.AddNode("producer_" + std::to_string(producerIndex++),
		                           neurus::CPUNode{neurus::PassNode{"ComposePass", {}}});
		auto* socket = node->AddOutput(portName);
		socket->id = portName;
		socket->data = neurus::CPUPort{portName, neurus::PortDirection::Output,
		                               std::move(type), 0, 0, tag};
		return socket;
	};
	const auto addDataOutput = [&](const std::string& nodeName, std::string_view dataKind,
	                               const neurus::CPUPort& port) -> neurus::RenderGraphData::SocketOutT* {
		auto node = neurus::CPUNode::ForKind(std::string(dataKind));
		auto* dataNode = graph.AddNode(nodeName, std::move(node));
		auto* socket = dataNode->AddOutput(port.name);
		socket->id = port.name;
		socket->data = port;
		return socket;
	};
	const auto problems = [&](const neurus::RenderGraphData::SocketOutT& output,
	                          std::string_view inputName) {
		const auto* input = neural->FindInput(inputName);
		EXPECT_NE(input, nullptr) << inputName;
		return neurus::CPUEdgeProblems(output, *input, catalog);
	};

	constexpr neurus::GraphExtent kRender = neurus::GraphExtent::Render;
	constexpr neurus::GraphLayers kSingle = neurus::GraphLayers::Single;
	struct AcceptedCase
	{
		const char* input;
		neurus::GraphFormat format;
		neurus::GraphUsage usage;
	};
	constexpr AcceptedCase accepted[] = {
		{"in_rgba16f", neurus::GraphFormat::Rgba16f, neurus::GraphUsage::ColorSampled},
		{"in_rgba16f", neurus::GraphFormat::Rgba16f, neurus::GraphUsage::StorageSampled},
		{"in_explicit_color", neurus::GraphFormat::Rgba16f, neurus::GraphUsage::ColorSampled},
		{"in_rgba8", neurus::GraphFormat::Rgba8Unorm, neurus::GraphUsage::ColorSampled},
		{"in_rgba8", neurus::GraphFormat::Rgba8Unorm, neurus::GraphUsage::StorageSampled},
		{"in_srgb8", neurus::GraphFormat::Rgba8Srgb, neurus::GraphUsage::ColorSampled},
		{"in_srgb8", neurus::GraphFormat::Rgba8Srgb, neurus::GraphUsage::StorageSampled},
		{"in_r8", neurus::GraphFormat::R8Unorm, neurus::GraphUsage::StorageSampled},
		{"in_r8", neurus::GraphFormat::R8Unorm, neurus::GraphUsage::ColorSampled},
		{"in_r32uint", neurus::GraphFormat::R32Uint, neurus::GraphUsage::StorageSampled},
		{"in_r32sfloat", neurus::GraphFormat::R32Sfloat, neurus::GraphUsage::StorageSampled},
		{"in_depth", neurus::GraphFormat::D32Sfloat, neurus::GraphUsage::DepthSampled},
	};
	for (const auto& entry : accepted)
	{
		SCOPED_TRACE(entry.input);
		auto* output = addPassOutput("out", "image2D", {entry.format, entry.usage, kRender, kSingle});
		EXPECT_TRUE(problems(*output, entry.input).empty());
	}

	const auto rejectedImage = [&](const char* input, neurus::GraphFormat format,
	                               neurus::GraphUsage usage, const char* fragment,
	                               neurus::GraphLayers layers = neurus::GraphLayers::Single) {
		auto* output = addPassOutput("out", "image2D", {format, usage, kRender, layers});
		const auto foundProblems = problems(*output, input);
		EXPECT_TRUE(std::any_of(foundProblems.begin(), foundProblems.end(),
		                        [&](const std::string& problem) {
			                        return problem.find(fragment) != std::string::npos;
		                        }))
		    << input << " -> " << fragment;
	};
	rejectedImage("in_depth", neurus::GraphFormat::D32Sfloat, neurus::GraphUsage::ColorSampled,
	              "compatible image usage");
	rejectedImage("in_depth", neurus::GraphFormat::D32Sfloat, neurus::GraphUsage::StorageSampled,
	              "compatible image usage");
	rejectedImage("in_rgba16f", neurus::GraphFormat::Rgba8Unorm, neurus::GraphUsage::StorageSampled,
	              "matching the manifest format");
	rejectedImage("in_rgba16f", neurus::GraphFormat::Rgba16f, neurus::GraphUsage::StorageSampled,
	              "single-layer", neurus::GraphLayers::Lights);
	rejectedImage("in_rgba16f", neurus::GraphFormat::Rgba16f, neurus::GraphUsage::Logical,
	              "compatible image usage");
	rejectedImage("in_explicit_color", neurus::GraphFormat::Rgba16f,
	              neurus::GraphUsage::StorageSampled, "compatible image usage");
	{
		auto* output = addPassOutput("out", "image2D", {neurus::GraphFormat::R32Uint,
		                                                neurus::GraphUsage::StorageSampled, kRender, kSingle});
		auto* input = neural->FindInput("in_r32uint");
		ASSERT_NE(input, nullptr);
		const auto savedType = input->data.type;
		input->data.type = "sampler2D";
		const auto foundProblems = problems(*output, "in_r32uint");
		EXPECT_TRUE(std::any_of(foundProblems.begin(), foundProblems.end(),
		                        [](const std::string& problem) {
			                        return problem.find("matching sampler type") != std::string::npos;
		                        }));
		input->data.type = savedType;
	}

	// A matching image output from a data node is still not a physical graph image.
	const auto ltc1 = neurus::FindDataKind("AreaLightLUT")->ports.Outputs().front();
	auto* lut = addDataOutput("area_lut", "AreaLightLUT", ltc1);
	const auto lutProblems = problems(*lut, "in_rgba16f");
	EXPECT_TRUE(std::any_of(lutProblems.begin(), lutProblems.end(), [](const std::string& problem) {
		return problem.find("pass-produced physical image") != std::string::npos;
	}));

	// Camera inputs require a Camera data node output.
	const auto cameraPort = neurus::FindDataKind("Camera")->ports.Outputs().front();
	auto* camera = addDataOutput("camera", "Camera", cameraPort);
	EXPECT_TRUE(problems(*camera, "view").empty());
	auto* image = addPassOutput("out", "image2D", {neurus::GraphFormat::Rgba16f,
	                                              neurus::GraphUsage::StorageSampled, kRender, kSingle});
	const auto cameraProblems = problems(*image, "view");
	EXPECT_TRUE(std::any_of(cameraProblems.begin(), cameraProblems.end(),
	                        [](const std::string& problem) {
		                        return problem.find("CameraUBO input requires") != std::string::npos;
	                        }));

	// StorageBuffer/UniformBuffer inputs accept only matching data-node outputs.
	const auto lightsPort = neurus::FindDataKind("LightingData")->ports.Outputs().front();
	auto* lightsData = addDataOutput("lighting_data", "LightingData", lightsPort);
	EXPECT_TRUE(problems(*lightsData, "lights").empty());
	EXPECT_FALSE(problems(*lightsData, "params").empty());
	const auto passBufferProblems = problems(*image, "lights");
	EXPECT_TRUE(std::any_of(passBufferProblems.begin(), passBufferProblems.end(),
	                        [](const std::string& problem) {
		                        return problem.find("data node buffer output") != std::string::npos;
	                        }));
	neurus::CPUPort uniformPort{"uniforms", neurus::PortDirection::Output, "UniformBuffer", 0, 0,
	                            neurus::GraphOutputTag{}};
	auto* uniformData = addDataOutput("uniform_data", "LightingData", uniformPort);
	EXPECT_TRUE(problems(*uniformData, "params").empty());
	neurus::CPUPort wrongUniform{"uniforms", neurus::PortDirection::Output, "StorageBuffer", 0, 0,
	                             neurus::GraphOutputTag{}};
	auto* wrongUniformData = addDataOutput("wrong_uniform_data", "LightingData", wrongUniform);
	const auto wrongUniformProblems = problems(*wrongUniformData, "params");
	EXPECT_TRUE(std::any_of(wrongUniformProblems.begin(), wrongUniformProblems.end(),
	                        [](const std::string& problem) {
		                        return problem.find("matching type") != std::string::npos;
	                        }));
}

TEST(CPUPorts, NeuralPassInputsAreRequiredAndAcceptValidGraphEdges)
{
	neurus::BuiltInRenderData defaults;
	const auto manifest = neurus::ParseNeuralManifest(R"({
		"inputs": [
			{"kind": "image", "name": "image", "type": "sampler2D", "model_dtype": "float16",
			 "storage_dtype": "float16", "shape": ["H", "W", 4], "format": "rgba16f",
			 "usage": "storage_sampled"},
			{"kind": "camera", "name": "camera", "type": "CameraUBO"},
			{"kind": "buffer", "name": "lights", "type": "StorageBuffer", "dtype": "float32",
			 "shape": ["N", 12]}
		],
		"outputs": [
			{"kind": "image", "name": "outputImage", "type": "image2D", "model_dtype": "float16",
			 "storage_dtype": "float16", "shape": ["H", "W", 4], "format": "rgba16f",
			 "usage": "storage_sampled"}
		]
	})");
	neurus::ResourceManager resources;
	auto shader = resources.Load<neurus::NeuralShader>("neural", "class NeuralPass:\n    pass\n");
	shader->SetCompiledProgram("class NeuralPass:\n    pass\n", manifest);
	auto graph = defaults.Graph()->Clone();
	auto* neural = graph->AddNode("neural", neurus::CPUNode{neurus::PassNode{"NeuralPass", shader}});
	neurus::ReconcilePassPorts(*graph, *neural, neurus::EffectivePassPorts(neural->data, defaults.Ports()));
	graph->sceneOutputs["color"] = {"neural", "outputImage"};

	const auto missing = neurus::ValidateCPUGraph(*graph, defaults);
	EXPECT_TRUE(HasDiagnostic(missing, "neural", "image", "not connected"));
	EXPECT_TRUE(HasDiagnostic(missing, "neural", "camera", "not connected"));
	EXPECT_TRUE(HasDiagnostic(missing, "neural", "lights", "not connected"));

	auto* fxaa = graph->FindNode("fxaa");
	auto* camera = graph->FindNode("camera");
	auto* lightingData = graph->FindNode("lighting_data");
	ASSERT_NE(fxaa, nullptr);
	ASSERT_NE(camera, nullptr);
	ASSERT_NE(lightingData, nullptr);
	ASSERT_TRUE(graph->Connect(fxaa->FindOutput("outputFXAA"), neural->FindInput("image")));
	ASSERT_TRUE(graph->Connect(camera->FindOutput("camera"), neural->FindInput("camera")));
	ASSERT_TRUE(graph->Connect(lightingData->FindOutput("pointLights"), neural->FindInput("lights")));
	EXPECT_TRUE(neurus::ValidateCPUGraph(*graph, defaults).empty());

	graph->Disconnect(neural->FindInput("camera")->incoming.from, neural->FindInput("camera"));
	EXPECT_TRUE(HasDiagnostic(neurus::ValidateCPUGraph(*graph, defaults),
	                          "neural", "camera", "not connected"));
}

TEST(CPUPorts, OptionalFlagRoundTripsAndDefaultsWhenAbsent)
{
	neurus::CPUPort camera{"camera", neurus::PortDirection::Input, "CameraUBO", 0, 0,
	                       std::nullopt, true};
	std::string saved;
	{
		std::ostringstream out;
		{
			cereal::JSONOutputArchive archive(out);
			archive(cereal::make_nvp("port", camera));
		}
		saved = out.str();
	}
	EXPECT_NE(saved.find("\"optional\":"), std::string::npos);

	neurus::CPUPort loaded;
	{
		std::istringstream in(saved);
		cereal::JSONInputArchive archive(in);
		archive(cereal::make_nvp("port", loaded));
	}
	EXPECT_EQ(loaded, camera);

	const std::string from = "\"optional\":";
	const auto at = saved.find(from);
	ASSERT_NE(at, std::string::npos);
	auto legacy = saved;
	legacy.replace(at, from.size(), "\"optional_old_build\":");
	neurus::CPUPort restored;
	{
		std::istringstream in(legacy);
		cereal::JSONInputArchive archive(in);
		archive(cereal::make_nvp("port", restored));
	}
	camera.optional = false;
	EXPECT_EQ(restored, camera);
}

TEST(CPUPorts, CameraResourceHasNoShaderAndUsesTypedLogicalOutput)
{
	neurus::BuiltInRenderData defaults;
	EXPECT_EQ(defaults.Ports().FindPassPorts("Camera"), nullptr);
	const auto* data = neurus::FindDataKind("Camera");
	ASSERT_NE(data, nullptr);
	const auto* ports = &data->ports;
	EXPECT_TRUE(ports->Inputs().empty());
	ASSERT_EQ(ports->Outputs().size(), 1u);
	EXPECT_EQ(ports->Outputs()[0].name, "camera");
	EXPECT_EQ(ports->Outputs()[0].type, "CameraUBO");
	EXPECT_TRUE(defaults.Ports().ExternalInputs("GeometryPass").empty());
	EXPECT_THROW(defaults.CreatePassShader("Camera", "camera shader"), std::invalid_argument);
	const auto* geometry = defaults.Ports().FindPassPorts("GeometryPass");
	ASSERT_NE(geometry, nullptr);
	ASSERT_NE(geometry->Find("camera", neurus::PortDirection::Input), nullptr);
	EXPECT_EQ(geometry->Find("camera", neurus::PortDirection::Input)->type, "CameraUBO");
}

TEST(CPUPorts, CameraInputUsesInstanceOrBlockNameAtItsDeclaredBinding)
{
	neurus::BuiltInRenderData defaults;
	auto shader = defaults.CreatePassShader("CustomComputePass", "camera aliases");
	auto& unit = shader->GetStage(neurus::ShaderType::COMPUTE);
	unit.code.insert(unit.code.find("void main"),
		"layout(std140, binding=7) uniform CameraUBO { mat4 viewProj; mat4 view; } activeCamera;\n");
	ASSERT_NO_THROW(neurus::ShaderLibrary::CompileEditedUnit(unit, neurus::ShaderType::COMPUTE, "camera aliases", false));
	const neurus::ShaderData* shaders[] = {shader.get()};
	auto ports = neurus::ExtractPassPorts("CustomComputePass", shaders);
	ASSERT_NE(ports.Find("activeCamera", neurus::PortDirection::Input), nullptr);
	EXPECT_EQ(ports.Find("activeCamera", neurus::PortDirection::Input)->binding, 7u);
	unit.parsed.ubuffer_list.front().varName.clear();
	ports = neurus::ExtractPassPorts("CustomComputePass", shaders);
	ASSERT_NE(ports.Find("CameraUBO", neurus::PortDirection::Input), nullptr);
	EXPECT_EQ(ports.Find("CameraUBO", neurus::PortDirection::Input)->type, "CameraUBO");
}

TEST(CPUPorts, OnlyCustomPassesAcceptAdditionalCameraInputs)
{
	neurus::BuiltInRenderData defaults;
	for (const auto& kind : neurus::kPassKinds)
	{
		// NeuralPass has no GLSL shader recipe; its source is Python.
		if (kind.shaders.empty())
			continue;
		for (const auto stage : {neurus::ShaderType::VERTEX, neurus::ShaderType::FRAGMENT,
		                         neurus::ShaderType::COMPUTE})
		{
			SCOPED_TRACE(std::string(kind.name) + " " + neurus::ShaderData::TypeToString(stage));
			auto shader = defaults.CreatePassShader(kind.name, "camera resource");
			if (!shader->HasStage(stage))
				continue;
			auto& unit = shader->GetStage(stage);
			// Geometry's vertex shader already declares this resource.
			if (std::ranges::any_of(unit.parsed.ubuffer_list, [](const auto& block) {
				return block.name == "CameraUBO";
			}))
			{
				EXPECT_NO_THROW(neurus::ValidatePassShader(kind.name, *shader, defaults));
				continue;
			}
			unit.code.insert(unit.code.find("void main"),
				"layout(std140, binding=31) uniform CameraUBO { mat4 viewProj; mat4 view; } activeCamera;\n");
			ASSERT_NO_THROW(neurus::ShaderLibrary::CompileEditedUnit(unit, stage, "camera resource", false));
			if (kind.name == "CustomComputePass")
			{
				const neurus::ShaderData* shaders[] = {shader.get()};
				const auto ports = neurus::ExtractPassPorts(std::string(kind.name), shaders);
				EXPECT_TRUE(ports.problems.empty());
				const auto* camera = ports.Find("activeCamera", neurus::PortDirection::Input);
				ASSERT_NE(camera, nullptr);
				EXPECT_EQ(camera->binding, 31u);
				EXPECT_EQ(camera->type, "CameraUBO");
				EXPECT_NO_THROW(neurus::ValidatePassShader(kind.name, *shader, defaults));
			}
			else
			{
				EXPECT_THROW(neurus::ValidatePassShader(kind.name, *shader, defaults), std::invalid_argument);
			}
		}
	}
}

TEST(CPUPorts, BuiltInDataInputsKeepAbiAndPassOwnedBindingsStrict)
{
	neurus::BuiltInRenderData defaults;
	auto shader = defaults.CreatePassShader("ComposePass", "camera contract");
	auto& unit = shader->GetStage(neurus::ShaderType::COMPUTE);
	const auto original = unit;
	for (const auto& declaration : {
		"layout(std140, binding=5) uniform CameraUBO { mat4 proj; vec4 view; } camera;",
		"layout(std140, row_major, binding=5) uniform CameraUBO { mat4 proj; mat4 view; } camera;",
		"layout(std140, binding=5) uniform CameraUBO { mat4 proj; layout(offset=80) mat4 view; } camera;",
		"layout(std140, set=1, binding=5) uniform CameraUBO { mat4 proj; mat4 view; } camera;",
		"layout(std140, binding=5) uniform CameraUBO { mat4 proj; mat4 view; } camera[2];",
		"layout(std140, binding=0) uniform CameraUBO { mat4 proj; mat4 view; } camera;",
		"layout(std140, binding=5) uniform UnknownData { mat4 proj; mat4 view; } camera;"})
	{
		SCOPED_TRACE(declaration);
		unit = original;
		unit.code.insert(unit.code.find("void main"), std::string(declaration) + "\n");
		ASSERT_NO_THROW(neurus::ShaderLibrary::CompileEditedUnit(unit, neurus::ShaderType::COMPUTE, "bad camera", false));
		EXPECT_THROW(neurus::ValidatePassShader("ComposePass", *shader, defaults), std::invalid_argument);
	}
	unit = original;
	ASSERT_NO_THROW(neurus::ValidatePassShader("ComposePass", *shader, defaults));
	unit.code.replace(unit.code.find("float halfViewHeight;"), std::string("float halfViewHeight;").size(),
	                  "vec4 halfViewHeight;");
	// Preserve the existing scalar use while deliberately changing its push ABI.
	unit.code.replace(unit.code.find("halfViewHeight)"), std::string("halfViewHeight)").size(), "halfViewHeight.x)");
	ASSERT_NO_THROW(neurus::ShaderLibrary::CompileEditedUnit(unit, neurus::ShaderType::COMPUTE, "changed push", false));
	EXPECT_THROW(neurus::ValidatePassShader("ComposePass", *shader, defaults), std::invalid_argument);

	// These bindings are internal UBOs, and therefore absent from graph image ports.
	auto ssao = defaults.CreatePassShader("SSAOPass", "internal binding collision");
	auto& ssaoUnit = ssao->GetStage(neurus::ShaderType::COMPUTE);
	ssaoUnit.code.insert(ssaoUnit.code.find("void main"),
		"layout(std140, binding=4) uniform CameraUBO { mat4 proj; mat4 view; } camera;\n");
	ASSERT_NO_THROW(neurus::ShaderLibrary::CompileEditedUnit(ssaoUnit, neurus::ShaderType::COMPUTE, "collision", false));
	EXPECT_THROW(neurus::ValidatePassShader("SSAOPass", *ssao, defaults), std::invalid_argument);
}
