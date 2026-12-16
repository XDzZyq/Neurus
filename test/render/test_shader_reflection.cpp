/**
 * @file test_shader_reflection.cpp
 * @brief Descriptor layout and push-constant reflection from the real shaders.
 */

#include <gtest/gtest.h>

#include "render/render_graph/ShaderReflection.hpp"
#include "asset/data/render_graph/CPUGraphValidation.hpp"
#include "asset/data/render_graph/PassKinds.hpp"
#include "asset/data/render_graph/PortSource.hpp"
#include "asset/data/shader/ShaderInterface.hpp"
#include "shader/BuiltInRenderData.hpp"
#include "shader/ShaderCompiler.hpp"
#include "shader/ComputeShader.hpp"
#include "shader/RenderShader.hpp"
#include "shader/ShaderLibrary.hpp"

#include <array>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

TEST(ShaderReflection, BuiltInRuntimeStagesKeepPortsWithoutAuthoringDocuments)
{
	neurus::BuiltInRenderData defaults;
	for (const auto& pass : neurus::kPassKinds)
	{
		if (pass.shaders.empty()) continue; // Camera has declared ports but no shader document.
		SCOPED_TRACE(std::string(pass.name));
		const auto source = defaults.ShaderFor(pass.shaders.front().name);
		ASSERT_TRUE(source);
		for (const auto stage : {neurus::ShaderType::VERTEX, neurus::ShaderType::FRAGMENT,
		                       neurus::ShaderType::COMPUTE})
		{
			const auto* unit = source->FindStage(stage);
			if (!unit) continue;
			EXPECT_FALSE(unit->spv.empty());
			EXPECT_TRUE(unit->parsed.ast.tree.empty());
			EXPECT_FALSE(unit->graph);
			const auto reflected = neurus::ReflectBuiltInShaderInterface(unit->spv, stage);
			EXPECT_EQ(reflected.uniform_list, unit->parsed.uniform_list);
			EXPECT_EQ(reflected.pass_list, unit->parsed.pass_list);
			EXPECT_EQ(reflected.ubuffer_list, unit->parsed.ubuffer_list);
			EXPECT_EQ(reflected.SB_list, unit->parsed.SB_list);
			EXPECT_EQ(reflected.push_constants, unit->parsed.push_constants);
			const std::string_view payload(reinterpret_cast<const char*>(unit->spv.data()),
				unit->spv.size() * sizeof(uint32_t));
			EXPECT_EQ(payload.find(unit->code.substr(0, 48)), std::string_view::npos);
		}
		const auto* ports = defaults.Ports().FindPassPorts(pass.name);
		ASSERT_TRUE(ports);
		EXPECT_TRUE(ports->problems.empty());
		std::vector<std::unique_ptr<neurus::ShaderData>> parsedSources;
		std::vector<const neurus::ShaderData*> parsedStages;
		std::vector<const neurus::ShaderData*> runtimeStages;
		for (const auto& recipe : pass.shaders)
		{
			const auto runtime = defaults.ShaderFor(recipe.name);
			ASSERT_TRUE(runtime);
			runtimeStages.push_back(runtime.get());
			if (!recipe.computePath.empty())
				parsedSources.push_back(neurus::ShaderLibrary::LoadComputeShader(std::string(recipe.name),
					std::string(recipe.computePath)));
			else
				parsedSources.push_back(neurus::ShaderLibrary::LoadRenderShader(std::string(recipe.name),
					std::string(recipe.vertexPath), std::string(recipe.fragmentPath)));
			ASSERT_TRUE(parsedSources.back());
			parsedStages.push_back(parsedSources.back().get());
		}
		auto expected = neurus::ExtractPassPorts(std::string(pass.name), parsedStages);
		neurus::AddDeclaredPassPorts(expected, pass);
		ASSERT_TRUE(expected.problems.empty());
		ASSERT_EQ(ports->ports.size(), expected.ports.size());
		for (const auto& port : expected.ports)
		{
			const auto* reflected = ports->Find(port.name, port.direction);
			ASSERT_TRUE(reflected) << port.name;
			EXPECT_EQ(*reflected, port);
		}
		const auto expectedLayout = neurus::ReflectDescriptorLayout(parsedStages, pass.optionalBindings);
		const auto runtimeLayout = neurus::ReflectDescriptorLayout(runtimeStages, pass.optionalBindings);
		ASSERT_EQ(runtimeLayout.bindings.size(), expectedLayout.bindings.size());
		EXPECT_EQ(runtimeLayout.bindingFlags, expectedLayout.bindingFlags);
		for (size_t binding = 0; binding < expectedLayout.bindings.size(); ++binding)
		{
			EXPECT_EQ(runtimeLayout.bindings[binding].binding, expectedLayout.bindings[binding].binding);
			EXPECT_EQ(runtimeLayout.bindings[binding].descriptorType, expectedLayout.bindings[binding].descriptorType);
			EXPECT_EQ(runtimeLayout.bindings[binding].descriptorCount, expectedLayout.bindings[binding].descriptorCount);
			EXPECT_EQ(runtimeLayout.bindings[binding].stageFlags, expectedLayout.bindings[binding].stageFlags);
		}
		const auto expectedPush = neurus::PushConstantRangeFromShaders(parsedStages, vk::ShaderStageFlagBits::eAll);
		const auto runtimePush = neurus::PushConstantRangeFromShaders(runtimeStages, vk::ShaderStageFlagBits::eAll);
		EXPECT_EQ(runtimePush.offset, expectedPush.offset);
		EXPECT_EQ(runtimePush.size, expectedPush.size);
		if (source->GetType() == neurus::ShaderType::COMPUTE)
		{
			neurus::ComputeShader runtime("runtime");
			runtime.GetStage(neurus::ShaderType::COMPUTE) = source->GetStage(neurus::ShaderType::COMPUTE);
			ASSERT_TRUE(runtime.CompileToSpv());
			EXPECT_TRUE(runtime.GetStage(neurus::ShaderType::COMPUTE).parsed.ast.tree.empty());
			EXPECT_FALSE(runtime.GetStage(neurus::ShaderType::COMPUTE).graph);
		}
		else
		{
			neurus::RenderShader runtime("runtime", source->GetStage(neurus::ShaderType::VERTEX),
				 source->GetStage(neurus::ShaderType::FRAGMENT));
			ASSERT_TRUE(runtime.CompileToSpv());
			EXPECT_TRUE(runtime.GetStage(neurus::ShaderType::VERTEX).parsed.ast.tree.empty());
			EXPECT_TRUE(runtime.GetStage(neurus::ShaderType::FRAGMENT).parsed.ast.tree.empty());
			EXPECT_FALSE(runtime.GetStage(neurus::ShaderType::VERTEX).graph);
			EXPECT_FALSE(runtime.GetStage(neurus::ShaderType::FRAGMENT).graph);
		}
		const auto copy = defaults.CreatePassShader(pass.name, "authored");
		for (const auto stage : {neurus::ShaderType::VERTEX, neurus::ShaderType::FRAGMENT,
		                       neurus::ShaderType::COMPUTE})
		{
			const auto* unit = copy->FindStage(stage);
			if (!unit) continue;
			EXPECT_EQ(unit->code, source->GetStage(stage).code);
			EXPECT_GT(unit->parsed.version, 0);
			EXPECT_TRUE(unit->parsed.ast.tree.empty());
			EXPECT_FALSE(unit->graph);
		}
		EXPECT_NO_THROW(neurus::ValidatePassShader(pass.name, *copy, defaults));
	}
}

TEST(ShaderReflection, OptimizedBuiltInKeepsNamedPortDeclarations)
{
	neurus::BuiltInRenderData defaults;
	const auto source = defaults.ShaderFor("compose");
	ASSERT_TRUE(source);
	const auto& stage = source->GetStage(neurus::ShaderType::COMPUTE);
	neurus::ShaderCompiler compiler;
	compiler.SetOptimizationLevel(shaderc_optimization_level_performance);
	compiler.SetGenerateDebugInfo(true);
	const auto words = compiler.CompileGlslToSpv(stage.code, shaderc_glsl_compute_shader, "main", "compose optimized");
	ASSERT_FALSE(words.empty()) << compiler.GetErrorMessage();
	const auto reflected = neurus::ReflectBuiltInShaderInterface(words, neurus::ShaderType::COMPUTE);
	EXPECT_EQ(reflected.uniform_list, stage.parsed.uniform_list);
	EXPECT_EQ(reflected.local_size_x, stage.parsed.local_size_x);
	EXPECT_EQ(reflected.local_size_y, stage.parsed.local_size_y);
	EXPECT_EQ(reflected.local_size_z, stage.parsed.local_size_z);
}

TEST(ShaderReflection, RowMajorPushMatrixUsesRowCountForRange)
{
	neurus::ShaderCompiler compiler;
	const std::string code = R"(#version 450
layout(local_size_x = 1, local_size_y = 1, local_size_z = 1) in;
layout(push_constant) uniform Params { layout(row_major) mat3x2 transform; } pc;
layout(set = 0, binding = 0) buffer Result { float value; } resultBuffer;
void main() { resultBuffer.value = pc.transform[0][0]; }
)";
	const auto words = compiler.CompileGlslToSpv(code, shaderc_glsl_compute_shader, "main", "row-major push");
	ASSERT_FALSE(words.empty()) << compiler.GetErrorMessage();
	const auto reflected = neurus::ReflectBuiltInShaderInterface(words, neurus::ShaderType::COMPUTE);
	ASSERT_EQ(reflected.push_constants.size(), 1u);
	EXPECT_EQ(reflected.push_constants.front().offset, 0u);
	EXPECT_EQ(reflected.push_constants.front().size, 32u);
	EXPECT_EQ(reflected.push_constants.front().typeName, "mat3x2");
}

TEST(ShaderReflection, CustomComputePreservesUnusedImageBindingsWithOptimization)
{
	neurus::BuiltInRenderData defaults;
	neurus::ComputeShader shader("optimized custom");
	auto& unit = shader.GetStage(neurus::ShaderType::COMPUTE);
	unit.code = R"(#version 450
layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;
layout(binding = 0) uniform sampler2D inputImage;
layout(binding = 2) uniform sampler2D unusedInput;
layout(rgba16f, binding = 1) uniform writeonly image2D outputImage;
void main()
{
	ivec2 pixel = ivec2(gl_GlobalInvocationID.xy);
	if (any(greaterThanEqual(pixel, imageSize(outputImage)))) return;
	imageStore(outputImage, pixel, texelFetch(inputImage, pixel, 0));
})";
	ASSERT_NO_THROW(neurus::ShaderLibrary::CompileEditedUnit(unit, neurus::ShaderType::COMPUTE, "custom", false));
	neurus::ShaderCompiler compiler;
	compiler.SetOptimizationLevel(shaderc_optimization_level_performance);
	unit.spv = compiler.CompileGlslToSpv(unit.code, shaderc_glsl_compute_shader, "main", "optimized custom");
	ASSERT_FALSE(unit.spv.empty()) << compiler.GetErrorMessage();
	const neurus::ShaderData* shaders[] = {&shader};
	const auto ports = neurus::ExtractPassPorts("CustomComputePass", shaders);
	EXPECT_TRUE(ports.problems.empty());
	EXPECT_EQ(ports.Inputs().size(), 2u);
	EXPECT_NO_THROW(neurus::ValidatePassShader("CustomComputePass", shader, defaults));
}

namespace {

using neurus::ReflectedDescriptorLayout;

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

const vk::DescriptorSetLayoutBinding* FindBinding(const ReflectedDescriptorLayout& layout,
                                                  const uint32_t binding)
{
	for (const vk::DescriptorSetLayoutBinding& candidate : layout.bindings)
	{
		if (candidate.binding == binding)
			return &candidate;
	}
	return nullptr;
}

vk::DescriptorBindingFlags FlagsFor(const ReflectedDescriptorLayout& layout,
                                    const uint32_t binding)
{
	for (size_t i = 0; i < layout.bindings.size(); ++i)
	{
		if (layout.bindings[i].binding == binding)
			return layout.bindingFlags[i];
	}
	return {};
}

void ExpectBinding(const ReflectedDescriptorLayout& layout,
                   const uint32_t binding,
                   const vk::DescriptorType type,
                   const vk::ShaderStageFlags stages,
                   const uint32_t count = 1)
{
	const vk::DescriptorSetLayoutBinding* found = FindBinding(layout, binding);
	ASSERT_NE(found, nullptr) << "binding " << binding;
	EXPECT_EQ(found->descriptorType, type) << "binding " << binding;
	EXPECT_EQ(found->descriptorCount, count) << "binding " << binding;
	EXPECT_EQ(found->stageFlags, stages) << "binding " << binding;
}

constexpr vk::ShaderStageFlags kCompute  = vk::ShaderStageFlagBits::eCompute;
constexpr vk::ShaderStageFlags kVertex   = vk::ShaderStageFlagBits::eVertex;
constexpr vk::ShaderStageFlags kFragment = vk::ShaderStageFlagBits::eFragment;

} // anonymous namespace

TEST(ShaderReflection, GeometryInterface)
{
	auto shader = LoadRender("GeometryPass",
	                         "res/shaders/render/gbuffer.vert.glsl",
	                         "res/shaders/render/gbuffer.frag.glsl");
	ASSERT_TRUE(shader);

	const std::array<const neurus::ShaderData*, 1> shaders = {shader.get()};
	const ReflectedDescriptorLayout layout = neurus::ReflectDescriptorLayout(shaders);

	ASSERT_EQ(layout.bindings.size(), 1u);
	ASSERT_EQ(layout.bindingFlags.size(), layout.bindings.size());
	ExpectBinding(layout, 0, vk::DescriptorType::eUniformBuffer, kVertex);

	const vk::PushConstantRange range = neurus::PushConstantRangeFromShaders(
		shaders, kVertex | kFragment);

	EXPECT_EQ(range.offset, 0u);
	EXPECT_EQ(range.size, 132u);
}

TEST(ShaderReflection, SsaoInterface)
{
	auto shader = LoadCompute("ssao", "res/shaders/compute/ssao.comp.glsl");
	ASSERT_TRUE(shader);

	const std::array<const neurus::ShaderData*, 1> shaders = {shader.get()};
	const ReflectedDescriptorLayout layout = neurus::ReflectDescriptorLayout(shaders);

	ASSERT_EQ(layout.bindings.size(), 6u);
	ExpectBinding(layout, 0, vk::DescriptorType::eCombinedImageSampler, kCompute);
	ExpectBinding(layout, 1, vk::DescriptorType::eCombinedImageSampler, kCompute);
	ExpectBinding(layout, 2, vk::DescriptorType::eCombinedImageSampler, kCompute);
	ExpectBinding(layout, 3, vk::DescriptorType::eStorageImage, kCompute);
	ExpectBinding(layout, 4, vk::DescriptorType::eUniformBuffer, kCompute);
	ExpectBinding(layout, 5, vk::DescriptorType::eUniformBuffer, kCompute);

	const vk::PushConstantRange range = neurus::PushConstantRangeFromShaders(shaders, kCompute);

	EXPECT_EQ(range.offset, 0u);
	EXPECT_EQ(range.size, 16u);
}

TEST(ShaderReflection, LightingInterface)
{
	auto shader = LoadCompute("lighting", "res/shaders/compute/pbr_lighting.comp.glsl");
	ASSERT_TRUE(shader);

	const std::array<const neurus::ShaderData*, 1> shaders = {shader.get()};
	const std::array<uint32_t, 4> optional = {5, 6, 11, 12};
	const ReflectedDescriptorLayout layout =
		neurus::ReflectDescriptorLayout(shaders, optional);

	ASSERT_EQ(layout.bindings.size(), 15u);

	for (uint32_t binding = 0; binding <= 3; ++binding)
		ExpectBinding(layout, binding, vk::DescriptorType::eCombinedImageSampler, kCompute);

	ExpectBinding(layout, 4, vk::DescriptorType::eStorageImage, kCompute);
	ExpectBinding(layout, 5, vk::DescriptorType::eStorageBuffer, kCompute);
	ExpectBinding(layout, 6, vk::DescriptorType::eStorageBuffer, kCompute);

	for (uint32_t binding = 7; binding <= 10; ++binding)
		ExpectBinding(layout, binding, vk::DescriptorType::eCombinedImageSampler, kCompute);

	ExpectBinding(layout, 11, vk::DescriptorType::eStorageBuffer, kCompute);
	ExpectBinding(layout, 12, vk::DescriptorType::eStorageBuffer, kCompute);
	ExpectBinding(layout, 13, vk::DescriptorType::eCombinedImageSampler, kCompute);
	ExpectBinding(layout, 14, vk::DescriptorType::eCombinedImageSampler, kCompute);

	EXPECT_NE(FlagsFor(layout, 5) & vk::DescriptorBindingFlagBits::ePartiallyBound,
	          vk::DescriptorBindingFlags{});
	EXPECT_NE(FlagsFor(layout, 6) & vk::DescriptorBindingFlagBits::ePartiallyBound,
	          vk::DescriptorBindingFlags{});
	EXPECT_NE(FlagsFor(layout, 11) & vk::DescriptorBindingFlagBits::ePartiallyBound,
	          vk::DescriptorBindingFlags{});
	EXPECT_NE(FlagsFor(layout, 12) & vk::DescriptorBindingFlagBits::ePartiallyBound,
	          vk::DescriptorBindingFlags{});
	// LTC tables are always resident, even with zero area lights.
	EXPECT_EQ(FlagsFor(layout, 13), vk::DescriptorBindingFlags{});
	EXPECT_EQ(FlagsFor(layout, 14), vk::DescriptorBindingFlags{});
	EXPECT_EQ(FlagsFor(layout, 0), vk::DescriptorBindingFlags{});
	EXPECT_EQ(FlagsFor(layout, 4), vk::DescriptorBindingFlags{});

	const vk::PushConstantRange range = neurus::PushConstantRangeFromShaders(shaders, kCompute);

	EXPECT_EQ(range.offset, 0u);
	EXPECT_EQ(range.size, 176u);
}

TEST(ShaderReflection, ComposeInterface)
{
	auto shader = LoadCompute("compose", "res/shaders/compute/compose.comp.glsl");
	ASSERT_TRUE(shader);

	const std::array<const neurus::ShaderData*, 1> shaders = {shader.get()};
	const ReflectedDescriptorLayout layout = neurus::ReflectDescriptorLayout(shaders);

	ASSERT_EQ(layout.bindings.size(), 4u);
	ExpectBinding(layout, 2, vk::DescriptorType::eCombinedImageSampler, kCompute);
	ExpectBinding(layout, 3, vk::DescriptorType::eCombinedImageSampler, kCompute);
	ExpectBinding(layout, 0, vk::DescriptorType::eCombinedImageSampler, kCompute);
	ExpectBinding(layout, 1, vk::DescriptorType::eStorageImage, kCompute);

	const vk::PushConstantRange range = neurus::PushConstantRangeFromShaders(shaders, kCompute);

	EXPECT_EQ(range.size, 12u); // gamma, halfViewWidth, halfViewHeight
}

TEST(ShaderReflection, FxaaInterface)
{
	auto shader = LoadCompute("fxaa", "res/shaders/compute/fxaa.comp.glsl");
	ASSERT_TRUE(shader);

	const std::array<const neurus::ShaderData*, 1> shaders = {shader.get()};
	const ReflectedDescriptorLayout layout = neurus::ReflectDescriptorLayout(shaders);

	ASSERT_EQ(layout.bindings.size(), 2u);
	ExpectBinding(layout, 0, vk::DescriptorType::eCombinedImageSampler, kCompute);
	ExpectBinding(layout, 1, vk::DescriptorType::eStorageImage, kCompute);

	const vk::PushConstantRange range = neurus::PushConstantRangeFromShaders(shaders, kCompute);

	EXPECT_EQ(range.size, 28u);
}

TEST(ShaderReflection, ShadowIntensityInterface)
{
	auto point = LoadCompute("shadow_eval", "res/shaders/compute/shadow_eval.comp.glsl");
	auto sun = LoadCompute("sun_shadow_eval", "res/shaders/compute/sun_shadow_eval.comp.glsl");
	ASSERT_TRUE(point);
	ASSERT_TRUE(sun);

	const std::array<const neurus::ShaderData*, 2> shaders = {point.get(), sun.get()};
	const ReflectedDescriptorLayout layout = neurus::ReflectDescriptorLayout(shaders);

	ASSERT_EQ(layout.bindings.size(), 3u);
	ExpectBinding(layout, 0, vk::DescriptorType::eCombinedImageSampler, kCompute);
	ExpectBinding(layout, 1, vk::DescriptorType::eCombinedImageSampler, kCompute);
	ExpectBinding(layout, 2, vk::DescriptorType::eStorageImage, kCompute);

	const std::array<const neurus::ShaderData*, 1> pointShaders = {point.get()};
	const std::array<const neurus::ShaderData*, 1> sunShaders = {sun.get()};

	const vk::PushConstantRange pointRange =
		neurus::PushConstantRangeFromShaders(pointShaders, kCompute);
	const vk::PushConstantRange sunRange =
		neurus::PushConstantRangeFromShaders(sunShaders, kCompute);

	EXPECT_EQ(pointRange.size, 48u);
	EXPECT_EQ(sunRange.size, 96u);
}

TEST(ShaderReflection, ShadowDepthInterface)
{
	auto shader = LoadRender("ShadowDepthMultiview",
	                         "res/shaders/render/shadow_depth_multiview.vert.glsl",
	                         "res/shaders/render/shadow_depth.frag.glsl");
	ASSERT_TRUE(shader);

	const std::array<const neurus::ShaderData*, 1> shaders = {shader.get()};
	const ReflectedDescriptorLayout layout = neurus::ReflectDescriptorLayout(shaders);

	ASSERT_EQ(layout.bindings.size(), 1u);
	ExpectBinding(layout, 0, vk::DescriptorType::eStorageBuffer, kVertex);

	const vk::PushConstantRange range = neurus::PushConstantRangeFromShaders(
		shaders, kVertex | kFragment);

	EXPECT_EQ(range.size, 80u);
}

TEST(ShaderReflection, ConflictingBindingThrows)
{
	neurus::ComputeShader shader("conflict");
	shader.GetStage(neurus::ShaderType::COMPUTE).parsed.SetUni(
		neurus::ParaType::CUSTOM, 1, "a", 0, "", "sampler2D", "");
	shader.GetStage(neurus::ShaderType::COMPUTE).parsed.SetSB(0, "B", {});

	const std::array<const neurus::ShaderData*, 1> shaders = {&shader};

	try
	{
		(void)neurus::ReflectDescriptorLayout(shaders);
		FAIL() << "expected a conflicting-binding exception";
	}
	catch (const std::runtime_error& error)
	{
		EXPECT_NE(std::string(error.what()).find("binding 0"), std::string::npos);
	}
}
