/**
 * @file test_pass_bindings.cpp
 * @brief Binding-plan construction from runtime graph sockets.
 */

#include <gtest/gtest.h>

#include "asset/data/render_graph/CPUPorts.hpp"
#include "render/passes/Pass.hpp"
#include "render/render_graph/RenderGraph.hpp"

#include <stdexcept>
#include <vector>

using namespace neurus;

namespace {

class SelfManagedPass : public Pass
{
public:
	std::vector<uint32_t> SelfManagedBindings() const override { return {1}; }
};

class PlainPass : public Pass
{
};

RenderGraph::NodeT* AddProducer(RenderGraph& graph, PlainPass& pass)
{
	CPUPorts ports;
	ports.ports = {{"source", PortDirection::Output, "image2D", 0, 0}};
	return graph.AddPass(&pass, ports);
}

} // anonymous namespace

TEST(PassBindings, BuildsImageInputsAndOutputs)
{
	CPUPorts ports;
	ports.ports = {
		{"selfManaged", PortDirection::Input, "sampler2D", 1, 0},
		{"gIn",   PortDirection::Input,  "sampler2D", 0, 0},
		{"gOut",  PortDirection::Output, "image2D",   2, 0},
		{"gFrag", PortDirection::Output, "vec4",      0, 0},
		{"gBuf",  PortDirection::Input,  "uniform",   3, 0},
	};

	PlainPass producer;
	SelfManagedPass pass;
	RenderGraph graph;
	auto* source = AddProducer(graph, producer);
	auto* node = graph.AddPass(&pass, ports, {"gBuf"});
	ASSERT_TRUE(graph.Connect(source, "source", node, "selfManaged"));
	ASSERT_TRUE(graph.Connect(source, "source", node, "gIn"));
	graph.Compile();

	const auto& bindings = node->data.Pass()->imageBindings;

	ASSERT_EQ(bindings.size(), 2u);

	EXPECT_EQ(bindings[0].port, "gIn");
	EXPECT_EQ(bindings[0].direction, PortDirection::Input);
	EXPECT_EQ(bindings[0].binding, 0u);
	EXPECT_EQ(bindings[0].type, vk::DescriptorType::eCombinedImageSampler);
	EXPECT_EQ(bindings[0].layout, vk::ImageLayout::eShaderReadOnlyOptimal);

	EXPECT_EQ(bindings[1].port, "gOut");
	EXPECT_EQ(bindings[1].direction, PortDirection::Output);
	EXPECT_EQ(bindings[1].binding, 2u);
	EXPECT_EQ(bindings[1].type, vk::DescriptorType::eStorageImage);
	EXPECT_EQ(bindings[1].layout, vk::ImageLayout::eGeneral);
}

TEST(PassBindings, UnconnectedExternalInputHasNoGraphBinding)
{
	CPUPorts ports;
	ports.ports = {
		{"gIn",  PortDirection::Input,  "sampler2D", 0, 0},
		{"gOut", PortDirection::Output, "image2D",   2, 0},
	};

	PlainPass pass;
	RenderGraph graph;
	auto* node = graph.AddPass(&pass, ports, {"gIn"});
	graph.Compile();

	const auto& bindings = node->data.Pass()->imageBindings;

	ASSERT_EQ(bindings.size(), 1u);
	EXPECT_EQ(bindings[0].port, "gOut");
	EXPECT_EQ(bindings[0].direction, PortDirection::Output);
}

TEST(PassBindings, DefaultPassHasNoSelfManagedBindings)
{
	CPUPorts ports;
	ports.ports = {
		{"gIn", PortDirection::Input, "sampler2D", 1, 0},
	};

	PlainPass producer;
	PlainPass pass;
	RenderGraph graph;
	auto* source = AddProducer(graph, producer);
	auto* node = graph.AddPass(&pass, ports);
	ASSERT_TRUE(graph.Connect(source, "source", node, "gIn"));
	graph.Compile();

	const auto& bindings = node->data.Pass()->imageBindings;

	ASSERT_EQ(bindings.size(), 1u);
	EXPECT_EQ(bindings[0].port, "gIn");
}

TEST(PassBindings, CameraSourceBuildsUniformBufferPlanAtAuthoredBinding)
{
	CPUPorts outputs;
	outputs.ports = {{"camera", PortDirection::Output, "CameraUBO", 0, 0}};
	CPUPorts inputs;
	inputs.ports = {{"viewCamera", PortDirection::Input, "CameraUBO", 7, 0}};
	PlainPass consumer;
	RenderGraph graph;
	auto* source = graph.AddDataSource("Camera", "camera");
	auto* node = graph.AddPass(&consumer, inputs, {}, "effect");
	ASSERT_TRUE(graph.Connect(source, "camera", node, "viewCamera"));
	ASSERT_NO_THROW(graph.Compile());
	const auto& bindings = node->data.Pass()->bufferBindings;
	ASSERT_EQ(bindings.size(), 1u);
	EXPECT_EQ(bindings.front().port, "viewCamera");
	EXPECT_EQ(bindings.front().binding, 7u);
	EXPECT_EQ(bindings.front().type, vk::DescriptorType::eUniformBuffer);
	EXPECT_TRUE(node->data.Pass()->imageBindings.empty());
	EXPECT_EQ(source->data.Pass(), nullptr);
	ASSERT_NE(source->data.Data(), nullptr);
	EXPECT_EQ(graph.PassCount(), 1u);
	ASSERT_EQ(graph.CompiledOrder().size(), 2u);
	EXPECT_EQ(graph.CompiledOrder().front(), source);
}

TEST(PassBindings, CameraSocketRequiresARealBufferProducer)
{
	CPUPorts outputs;
	outputs.ports = {{"camera", PortDirection::Output, "CameraUBO", 0, 0}};
	CPUPorts inputs;
	inputs.ports = {{"viewCamera", PortDirection::Input, "CameraUBO", 7, 0}};
	PlainPass impostor;
	PlainPass consumer;
	RenderGraph graph;
	auto* source = graph.AddPass(&impostor, outputs, {}, "impostor");
	auto* node = graph.AddPass(&consumer, inputs, {}, "effect");
	ASSERT_TRUE(graph.Connect(source, "camera", node, "viewCamera"));
	// Matching socket labels alone cannot provide a descriptor buffer.
	EXPECT_THROW(graph.Compile(), std::runtime_error);
	EXPECT_TRUE(node->data.Pass()->bufferBindings.empty());
}

TEST(PassBindings, CameraInputCannotBypassConnectionRequirementAsExternal)
{
	CPUPorts inputs;
	inputs.ports = {{"viewCamera", PortDirection::Input, "CameraUBO", 7, 0}};
	PlainPass consumer;
	RenderGraph graph;
	auto* node = graph.AddPass(&consumer, inputs, {"viewCamera"}, "effect");
	EXPECT_THROW(graph.Compile(), std::runtime_error);
	EXPECT_TRUE(node->data.Pass()->bufferBindings.empty());
}

TEST(PassBindings, DataNodeStorageBufferPortBuildsStorageBindingPlan)
{
	CPUPorts inputs;
	inputs.ports = {{"LightBuffer", PortDirection::Input, "StorageBuffer", 5, 0}};
	PlainPass consumer;
	RenderGraph graph;
	auto* source = graph.AddDataSource("LightingData", "lights");
	auto* node = graph.AddPass(&consumer, inputs, {}, "shading");
	ASSERT_TRUE(graph.Connect(source, "pointLights", node, "LightBuffer"));
	ASSERT_NO_THROW(graph.Compile());
	const auto& bindings = node->data.Pass()->bufferBindings;
	ASSERT_EQ(bindings.size(), 1u);
	EXPECT_EQ(bindings[0].port, "LightBuffer");
	EXPECT_EQ(bindings[0].binding, 5u);
	EXPECT_EQ(bindings[0].type, vk::DescriptorType::eStorageBuffer);
	EXPECT_FALSE(bindings[0].optional);
	EXPECT_TRUE(node->data.Pass()->imageBindings.empty());
}

TEST(PassBindings, OptionalDataBufferPortBuildsOptionalBindingPlan)
{
	CPUPorts inputs;
	inputs.ports = {{"LightBuffer", PortDirection::Input, "StorageBuffer", 5, 0,
	                 std::nullopt, true}};
	PlainPass consumer;
	RenderGraph graph;
	auto* source = graph.AddDataSource("LightingData", "lights");
	auto* node = graph.AddPass(&consumer, inputs, {}, "shading");
	ASSERT_TRUE(graph.Connect(source, "pointLights", node, "LightBuffer"));
	ASSERT_NO_THROW(graph.Compile());
	const auto& bindings = node->data.Pass()->bufferBindings;
	ASSERT_EQ(bindings.size(), 1u);
	EXPECT_EQ(bindings[0].port, "LightBuffer");
	EXPECT_EQ(bindings[0].binding, 5u);
	EXPECT_EQ(bindings[0].type, vk::DescriptorType::eStorageBuffer);
	EXPECT_TRUE(bindings[0].optional);
}

TEST(PassBindings, DataNodeSamplerPortBuildsCombinedImageBindingPlan)
{
	CPUPorts inputs;
	inputs.ports = {{"U_Irradiance", PortDirection::Input, "samplerCube", 8, 0}};
	PlainPass consumer;
	RenderGraph graph;
	auto* source = graph.AddDataSource("Environment", "env");
	auto* node = graph.AddPass(&consumer, inputs, {}, "lighting");
	ASSERT_TRUE(graph.Connect(source, "irradiance", node, "U_Irradiance"));
	ASSERT_NO_THROW(graph.Compile());
	const auto& bindings = node->data.Pass()->imageBindings;
	ASSERT_EQ(bindings.size(), 1u);
	EXPECT_EQ(bindings[0].port, "U_Irradiance");
	EXPECT_EQ(bindings[0].direction, PortDirection::Input);
	EXPECT_EQ(bindings[0].binding, 8u);
	EXPECT_EQ(bindings[0].type, vk::DescriptorType::eCombinedImageSampler);
	EXPECT_EQ(bindings[0].layout, vk::ImageLayout::eShaderReadOnlyOptimal);
	EXPECT_TRUE(node->data.Pass()->bufferBindings.empty());
}

TEST(PassBindings, DataNodeOutputTypeMismatchFailsCompile)
{
	CPUPorts inputs;
	inputs.ports = {{"U_Irradiance", PortDirection::Input, "sampler2D", 8, 0}};
	PlainPass consumer;
	RenderGraph graph;
	auto* source = graph.AddDataSource("Environment", "env");
	auto* node = graph.AddPass(&consumer, inputs, {}, "lighting");
	ASSERT_TRUE(graph.Connect(source, "irradiance", node, "U_Irradiance"));
	EXPECT_THROW(graph.Compile(), std::runtime_error);
}
