/**
 * @file test_graph_access.cpp
 * @brief Graph access usage to state/read-write mappings.
 */

#include <gtest/gtest.h>

#include "shared/TestVulkanShared.hpp"
#include "render/render_graph/GraphAccess.hpp"
#include "render/render_graph/GraphBarrierPlan.hpp"
#include "render/render_graph/RenderExecutionPlan.hpp"

#include <array>
#include <optional>
#include <vector>

using namespace neurus;

class GraphAccessDeviceTest : public VulkanTestShared
{
};

TEST(GraphAccessMapping, MapsImageUsagesToStatesAndReadWrite)
{
	EXPECT_EQ(RequiredImageState(GraphImageUsage::SampledRead), ImageState::ColorShaderRead);
	EXPECT_EQ(RequiredImageState(GraphImageUsage::DepthSampledRead), ImageState::DepthShaderRead);
	EXPECT_EQ(RequiredImageState(GraphImageUsage::StorageWrite), ImageState::ShaderWrite);
	EXPECT_EQ(RequiredImageState(GraphImageUsage::ColorAttachment), ImageState::ColorAttachment);
	EXPECT_EQ(RequiredImageState(GraphImageUsage::DepthAttachment), ImageState::DepthAttachment);
	EXPECT_EQ(RequiredImageState(GraphImageUsage::TransferRead), ImageState::TransferSrc);
	EXPECT_EQ(RequiredImageState(GraphImageUsage::TransferWrite), ImageState::TransferDst);
	EXPECT_TRUE(GraphImageUsageReads(GraphImageUsage::SampledRead));
	EXPECT_FALSE(GraphImageUsageWrites(GraphImageUsage::SampledRead));
	EXPECT_TRUE(GraphImageUsageWrites(GraphImageUsage::ColorAttachment));
	EXPECT_TRUE(GraphImageUsageReads(GraphImageUsage::ColorAttachment));
	EXPECT_TRUE(GraphImageUsageWrites(GraphImageUsage::StorageWrite));
	EXPECT_FALSE(GraphImageUsageReads(GraphImageUsage::StorageWrite));
}

TEST(GraphAccessMapping, MapsBufferUsagesIncludingShaderReadAndPseudoWrites)
{
	EXPECT_EQ(RequiredBufferState(GraphBufferUsage::TransferRead), BufferState::TransferSrc);
	EXPECT_EQ(RequiredBufferState(GraphBufferUsage::TransferWrite), BufferState::TransferDst);
	EXPECT_EQ(RequiredBufferState(GraphBufferUsage::ShaderRead), BufferState::ShaderRead);
	EXPECT_EQ(RequiredBufferState(GraphBufferUsage::HostRead), BufferState::HostRead);
	EXPECT_EQ(RequiredBufferState(GraphBufferUsage::HostWrite), BufferState::HostWrite);
	EXPECT_EQ(RequiredBufferState(GraphBufferUsage::ExternalWrite), BufferState::General);
	EXPECT_EQ(RequiredBufferState(GraphBufferUsage::ExternalRead), BufferState::General);
	EXPECT_TRUE(GraphBufferUsageReads(GraphBufferUsage::ShaderRead));
	EXPECT_FALSE(GraphBufferUsageWrites(GraphBufferUsage::ShaderRead));
	EXPECT_FALSE(GraphBufferUsageReads(GraphBufferUsage::HostWrite));
	EXPECT_TRUE(GraphBufferUsageReads(GraphBufferUsage::ExternalRead));
	EXPECT_FALSE(GraphBufferUsageWrites(GraphBufferUsage::ExternalRead));
	EXPECT_FALSE(GraphBufferUsageReads(GraphBufferUsage::ExternalWrite));
	EXPECT_TRUE(GraphBufferUsageWrites(GraphBufferUsage::ExternalWrite));
}

TEST(GraphAccessMapping, ClassifiesDepthImageFormats)
{
	EXPECT_TRUE(IsDepthImageFormat(vk::Format::eD16Unorm));
	EXPECT_TRUE(IsDepthImageFormat(vk::Format::eD16UnormS8Uint));
	EXPECT_TRUE(IsDepthImageFormat(vk::Format::eD24UnormS8Uint));
	EXPECT_TRUE(IsDepthImageFormat(vk::Format::eX8D24UnormPack32));
	EXPECT_TRUE(IsDepthImageFormat(vk::Format::eD32Sfloat));
	EXPECT_TRUE(IsDepthImageFormat(vk::Format::eD32SfloatS8Uint));
	EXPECT_FALSE(IsDepthImageFormat(vk::Format::eR8G8B8A8Unorm));
	EXPECT_FALSE(IsDepthImageFormat(vk::Format::eR16G16B16A16Sfloat));
	EXPECT_FALSE(IsDepthImageFormat(vk::Format::eR32Uint));
	EXPECT_FALSE(IsDepthImageFormat(vk::Format::eS8Uint));
}

TEST(GraphAccessMapping, SkipsPortsWithoutGraphImages)
{
	Image image;
	std::vector<GraphImageAccess> out;

	AppendPortImageAccess("camera", PortDirection::Input, "CameraUBO", &image, {},
	                      GraphAccessPhase::Pass, out);
	AppendPortImageAccess("ubo", PortDirection::Input, "UniformBuffer", &image, {},
	                      GraphAccessPhase::Pass, out);
	AppendPortImageAccess("ssbo", PortDirection::Input, "StorageBuffer", &image, {},
	                      GraphAccessPhase::Pass, out);
	AppendPortImageAccess("shadow", PortDirection::Output, "logical", &image, {},
	                      GraphAccessPhase::Pass, out);
	AppendPortImageAccess("missing", PortDirection::Input, "sampler2D", nullptr, {},
	                      GraphAccessPhase::Pass, out);
	AppendPortImageAccess("nonSamplerInput", PortDirection::Input, "vec4", &image, {},
	                      GraphAccessPhase::Pass, out);
	EXPECT_TRUE(out.empty());
}

TEST_F(GraphAccessDeviceTest, ClassifiesPortsAndAppliesOverrides)
{
	if (!m_hasVulkan) GTEST_SKIP() << "No Vulkan-capable GPU found.";

	auto& pd = PhysicalDevice();
	const auto fmtProps = pd.getFormatProperties(vk::Format::eD32Sfloat);
	if (!(fmtProps.optimalTilingFeatures & vk::FormatFeatureFlagBits::eDepthStencilAttachment))
		GTEST_SKIP() << "D32_SFLOAT depth attachment not supported.";

	Image color(*m_device, pd, {32, 32}, vk::Format::eR8G8B8A8Unorm,
	            vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst, 1);
	Image depth(*m_device, pd, {32, 32}, vk::Format::eD32Sfloat,
	            vk::ImageUsageFlagBits::eDepthStencilAttachment | vk::ImageUsageFlagBits::eSampled,
	            1, Image::ImageType::eDepthStencil);

	std::vector<GraphImageAccess> out;

	// Sampler inputs select color vs depth shader read by the resolved format.
	AppendPortImageAccess("colorInput", PortDirection::Input, "sampler2D", &color, {},
	                      GraphAccessPhase::NeuralRead, out);
	ASSERT_EQ(out.size(), 1u);
	EXPECT_EQ(out[0].image, &color);
	EXPECT_EQ(out[0].usage, GraphImageUsage::SampledRead);
	EXPECT_EQ(out[0].phase, GraphAccessPhase::NeuralRead);
	EXPECT_EQ(out[0].timing, GraphAccessTiming::Before);
	EXPECT_FALSE(out[0].clearWhenUndefined.has_value());

	AppendPortImageAccess("depthInput", PortDirection::Input, "sampler2D", &depth, {},
	                      GraphAccessPhase::Pass, out);
	ASSERT_EQ(out.size(), 2u);
	EXPECT_EQ(out[1].image, &depth);
	EXPECT_EQ(out[1].usage, GraphImageUsage::DepthSampledRead);
	EXPECT_EQ(out[1].phase, GraphAccessPhase::Pass);
	EXPECT_EQ(out[1].timing, GraphAccessTiming::Before);

	// Outputs classify by declared port type: storage image, depth, color.
	AppendPortImageAccess("outputStorage", PortDirection::Output, "image2D", &color, {},
	                      GraphAccessPhase::NeuralWrite, out);
	AppendPortImageAccess("outputDepth", PortDirection::Output, "d32_sfloat", &depth, {},
	                      GraphAccessPhase::Pass, out);
	AppendPortImageAccess("outputColor", PortDirection::Output, "vec4", &color, {},
	                      GraphAccessPhase::Pass, out);
	ASSERT_EQ(out.size(), 5u);
	EXPECT_EQ(out[2].image, &color);
	EXPECT_EQ(out[2].usage, GraphImageUsage::StorageWrite);
	EXPECT_EQ(out[2].phase, GraphAccessPhase::NeuralWrite);
	EXPECT_EQ(out[2].timing, GraphAccessTiming::Before);
	EXPECT_EQ(out[3].image, &depth);
	EXPECT_EQ(out[3].usage, GraphImageUsage::DepthAttachment);
	EXPECT_EQ(out[4].image, &color);
	EXPECT_EQ(out[4].usage, GraphImageUsage::ColorAttachment);

	const vk::ClearColorValue clearColor(std::array<float, 4>{0.25f, 0.5f, 0.75f, 1.0f});
	const std::vector<GraphPortAccessOverride> overrides = {
		{"depthInput", PortDirection::Input, GraphImageUsage::TransferRead,
		 GraphAccessPhase::NeuralRead,
		 std::optional<vk::ClearColorValue>(clearColor)},
	};

	// A non-matching override leaves the default usage/phase and no clear.
	AppendPortImageAccess("colorInput", PortDirection::Input, "sampler2D", &color, overrides,
	                      GraphAccessPhase::NeuralWrite, out);
	ASSERT_EQ(out.size(), 6u);
	EXPECT_EQ(out[5].image, &color);
	EXPECT_EQ(out[5].usage, GraphImageUsage::SampledRead);
	EXPECT_EQ(out[5].phase, GraphAccessPhase::NeuralWrite);
	EXPECT_EQ(out[5].timing, GraphAccessTiming::Before);
	EXPECT_FALSE(out[5].clearWhenUndefined.has_value());

	// A matching override replaces usage/phase and carries its clear request.
	AppendPortImageAccess("depthInput", PortDirection::Input, "sampler2D", &depth, overrides,
	                      GraphAccessPhase::Pass, out);
	ASSERT_EQ(out.size(), 7u);
	EXPECT_EQ(out[6].image, &depth);
	EXPECT_EQ(out[6].usage, GraphImageUsage::TransferRead);
	EXPECT_EQ(out[6].phase, GraphAccessPhase::NeuralRead);
	EXPECT_EQ(out[6].timing, GraphAccessTiming::Before);
	ASSERT_TRUE(out[6].clearWhenUndefined.has_value());
	for (int i = 0; i < 4; ++i)
		EXPECT_EQ(out[6].clearWhenUndefined->float32[i], clearColor.float32[i]);
}

TEST_F(GraphAccessDeviceTest, AppliesPerPortOverridesAndGroupsByPhase)
{
	if (!m_hasVulkan) GTEST_SKIP() << "No Vulkan-capable GPU found.";

	auto& pd = PhysicalDevice();
	Image color(*m_device, pd, {32, 32}, vk::Format::eR8G8B8A8Unorm,
	            vk::ImageUsageFlagBits::eSampled |
	                vk::ImageUsageFlagBits::eTransferSrc |
	                vk::ImageUsageFlagBits::eTransferDst,
	            1);
	Image depth(*m_device, pd, {32, 32}, vk::Format::eD32Sfloat,
	            vk::ImageUsageFlagBits::eDepthStencilAttachment |
	                vk::ImageUsageFlagBits::eSampled |
	                vk::ImageUsageFlagBits::eTransferSrc |
	                vk::ImageUsageFlagBits::eTransferDst,
	            1, Image::ImageType::eDepthStencil);

	const std::vector<GraphPortAccessOverride> overrides = {
		{"colorIn", PortDirection::Input, GraphImageUsage::TransferRead, GraphAccessPhase::NeuralRead},
		{"countsIn", PortDirection::Input, GraphImageUsage::TransferRead, GraphAccessPhase::NeuralRead},
		{"colorOut", PortDirection::Output, GraphImageUsage::TransferWrite, GraphAccessPhase::NeuralWrite},
		{"countsOut", PortDirection::Output, GraphImageUsage::TransferWrite, GraphAccessPhase::NeuralWrite},
	};

	std::vector<GraphImageAccess> out;
	AppendPortImageAccess("colorIn", PortDirection::Input, "sampler2D", &color, overrides,
	                      GraphAccessPhase::Pass, out);
	AppendPortImageAccess("countsIn", PortDirection::Input, "usampler2D", &depth, overrides,
	                      GraphAccessPhase::Pass, out);
	AppendPortImageAccess("colorOut", PortDirection::Output, "image2D", &color, overrides,
	                      GraphAccessPhase::Pass, out);
	AppendPortImageAccess("countsOut", PortDirection::Output, "image2D", &depth, overrides,
	                      GraphAccessPhase::Pass, out);
	ASSERT_EQ(out.size(), 4u);

	GraphNodeAccess access;
	access.images = out;
	GroupGraphAccessesByPhase(access);
	ASSERT_EQ(access.images.size(), 4u);
	EXPECT_EQ(access.images[0].image, &color);
	EXPECT_EQ(access.images[0].usage, GraphImageUsage::TransferRead);
	EXPECT_EQ(access.images[0].phase, GraphAccessPhase::NeuralRead);
	EXPECT_EQ(access.images[1].image, &depth);
	EXPECT_EQ(access.images[1].usage, GraphImageUsage::TransferRead);
	EXPECT_EQ(access.images[1].phase, GraphAccessPhase::NeuralRead);
	EXPECT_EQ(access.images[2].image, &color);
	EXPECT_EQ(access.images[2].usage, GraphImageUsage::TransferWrite);
	EXPECT_EQ(access.images[2].phase, GraphAccessPhase::NeuralWrite);
	EXPECT_EQ(access.images[3].image, &depth);
	EXPECT_EQ(access.images[3].usage, GraphImageUsage::TransferWrite);
	EXPECT_EQ(access.images[3].phase, GraphAccessPhase::NeuralWrite);
}

TEST_F(GraphAccessDeviceTest, MatchesOverridesByNameAndDirection)
{
	if (!m_hasVulkan) GTEST_SKIP() << "No Vulkan-capable GPU found.";

	auto& pd = PhysicalDevice();
	Image color(*m_device, pd, {32, 32}, vk::Format::eR8G8B8A8Unorm,
	            vk::ImageUsageFlagBits::eSampled |
	                vk::ImageUsageFlagBits::eTransferSrc |
	                vk::ImageUsageFlagBits::eTransferDst,
	            1);

	const std::vector<GraphPortAccessOverride> overrides = {
		{"shared", PortDirection::Input, GraphImageUsage::TransferRead,
		 GraphAccessPhase::NeuralRead},
		{"shared", PortDirection::Output, GraphImageUsage::TransferWrite,
		 GraphAccessPhase::NeuralWrite},
		{"duplicate", PortDirection::Input, GraphImageUsage::TransferRead,
		 GraphAccessPhase::NeuralRead},
		{"duplicate", PortDirection::Input, GraphImageUsage::TransferWrite,
		 GraphAccessPhase::NeuralWrite},
	};

	std::vector<GraphImageAccess> out;
	AppendPortImageAccess("shared", PortDirection::Input, "sampler2D", &color, overrides,
	                      GraphAccessPhase::Pass, out);
	AppendPortImageAccess("shared", PortDirection::Output, "image2D", &color, overrides,
	                      GraphAccessPhase::Pass, out);
	AppendPortImageAccess("duplicate", PortDirection::Input, "sampler2D", &color, overrides,
	                      GraphAccessPhase::Pass, out);
	AppendPortImageAccess("duplicate", PortDirection::Output, "image2D", &color, overrides,
	                      GraphAccessPhase::Pass, out);
	ASSERT_EQ(out.size(), 4u);

	EXPECT_EQ(out[0].usage, GraphImageUsage::TransferRead);
	EXPECT_EQ(out[0].phase, GraphAccessPhase::NeuralRead);
	EXPECT_EQ(out[1].usage, GraphImageUsage::TransferWrite);
	EXPECT_EQ(out[1].phase, GraphAccessPhase::NeuralWrite);
	// Duplicate same-name/same-direction overrides keep first-match behavior.
	EXPECT_EQ(out[2].usage, GraphImageUsage::TransferRead);
	EXPECT_EQ(out[2].phase, GraphAccessPhase::NeuralRead);
	// An input override never leaks into the same-named output.
	EXPECT_EQ(out[3].usage, GraphImageUsage::StorageWrite);
	EXPECT_EQ(out[3].phase, GraphAccessPhase::Pass);
}
