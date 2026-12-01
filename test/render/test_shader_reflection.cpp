/**
 * @file test_shader_reflection.cpp
 * @brief Descriptor layout and push-constant reflection from the real shaders.
 */

#include <gtest/gtest.h>

#include "render/render_graph/ShaderReflection.hpp"
#include "asset/data/render_graph/CPUGraphValidation.hpp"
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
