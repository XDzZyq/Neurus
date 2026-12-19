/**
 * @file test_graph_barriers.cpp
 * @brief Graph barrier planner state machine, emission and commit helpers.
 */

#include <gtest/gtest.h>

#include "shared/TestVulkanShared.hpp"

#include "render/Barrier.hpp"
#include "render/Image.hpp"
#include "render/buffers/CPUBuffer.hpp"
#include "render/buffers/GPUBuffer.hpp"
#include "render/render_graph/GraphBarrierPlan.hpp"
#include "render/render_graph/RenderExecutionPlan.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <optional>
#include <vector>

using namespace neurus;

namespace {

GraphImageAccess makeImageAccess(Image* image,
                                 GraphImageUsage usage,
                                 GraphAccessPhase phase = GraphAccessPhase::Pass,
                                 GraphAccessTiming timing = GraphAccessTiming::Before)
{
	GraphImageAccess access;
	access.image = image;
	access.usage = usage;
	access.phase = phase;
	access.timing = timing;
	return access;
}

GraphBufferAccess makeBufferAccess(Buffer* buffer,
                                   GraphBufferUsage usage,
                                   GraphAccessPhase phase = GraphAccessPhase::Pass,
                                   GraphAccessTiming timing = GraphAccessTiming::Before)
{
	GraphBufferAccess access;
	access.buffer = buffer;
	access.usage = usage;
	access.phase = phase;
	access.timing = timing;
	return access;
}

bool containsPred(const std::vector<size_t>& preds, const size_t value)
{
	return std::find(preds.begin(), preds.end(), value) != preds.end();
}

} // anonymous namespace

class GraphBarrierPlanner : public VulkanTestShared
{
protected:
	Image makeColorImage()
	{
		return Image(*m_device, PhysicalDevice(), {32, 32}, vk::Format::eR8G8B8A8Unorm,
		             vk::ImageUsageFlagBits::eSampled |
		                 vk::ImageUsageFlagBits::eTransferSrc |
		                 vk::ImageUsageFlagBits::eTransferDst |
		                 vk::ImageUsageFlagBits::eColorAttachment,
		             1);
	}

	Image makeDepthImage()
	{
		return Image(*m_device, PhysicalDevice(), {32, 32}, vk::Format::eD32Sfloat,
		             vk::ImageUsageFlagBits::eSampled |
		                 vk::ImageUsageFlagBits::eTransferSrc |
		                 vk::ImageUsageFlagBits::eDepthStencilAttachment,
		             1);
	}

	GPUBuffer makeBuffer()
	{
		return GPUBuffer(*m_device, PhysicalDevice(), *m_queue, m_graphicsQueueFamily, 256,
		                 vk::BufferUsageFlagBits::eTransferSrc |
		                     vk::BufferUsageFlagBits::eTransferDst |
		                     vk::BufferUsageFlagBits::eUniformBuffer |
		                     vk::BufferUsageFlagBits::eStorageBuffer);
	}
};

TEST_F(GraphBarrierPlanner, WriteThenReadTransitionsBeforeReader)
{
	if (!m_hasVulkan)
		GTEST_SKIP() << "No Vulkan-capable GPU found.";

	Image image = makeColorImage();
	ASSERT_EQ(image.State(), ImageState::Undefined);

	GraphNodeAccess writer;
	writer.images.push_back(makeImageAccess(&image, GraphImageUsage::StorageWrite));
	GraphNodeAccess reader;
	reader.images.push_back(makeImageAccess(&image, GraphImageUsage::SampledRead));

	const std::vector<GraphNodeAccess> nodes = {writer, reader};
	const GraphBarrierPlan plan = PlanGraphBarriers(nodes);

	ASSERT_EQ(plan.nodes.size(), 2u);
	ASSERT_EQ(plan.nodes[0].passBefore.images.size(), 1u);
	EXPECT_EQ(plan.nodes[0].passBefore.images[0].image, &image);
	EXPECT_EQ(plan.nodes[0].passBefore.images[0].before, ImageState::Undefined);
	EXPECT_EQ(plan.nodes[0].passBefore.images[0].after, ImageState::ShaderWrite);
	EXPECT_FALSE(plan.nodes[0].passBefore.images[0].clearAfter.has_value());

	ASSERT_EQ(plan.nodes[1].passBefore.images.size(), 1u);
	EXPECT_EQ(plan.nodes[1].passBefore.images[0].image, &image);
	EXPECT_EQ(plan.nodes[1].passBefore.images[0].before, ImageState::ShaderWrite);
	EXPECT_EQ(plan.nodes[1].passBefore.images[0].after, ImageState::ColorShaderRead);
	EXPECT_TRUE(containsPred(plan.nodes[1].workPredecessors, 0));
	EXPECT_TRUE(plan.nodes[1].barrierPredecessors.empty());

	const auto finalState = plan.finalImageStates.find(&image);
	ASSERT_NE(finalState, plan.finalImageStates.end());
	EXPECT_EQ(finalState->second, ImageState::ColorShaderRead);
}

TEST_F(GraphBarrierPlanner, ExtraShadowTargetsOrderDepthBeforeIntensity)
{
	if (!m_hasVulkan)
		GTEST_SKIP() << "No Vulkan-capable GPU found.";

	Image shadowMap = makeDepthImage();

	GraphNodeAccess depthPass;
	depthPass.images.push_back(
		makeImageAccess(&shadowMap, GraphImageUsage::DepthAttachment));
	GraphNodeAccess intensityPass;
	intensityPass.images.push_back(
		makeImageAccess(&shadowMap, GraphImageUsage::DepthSampledRead));

	const std::vector<GraphNodeAccess> nodes = {depthPass, intensityPass};
	const GraphBarrierPlan plan = PlanGraphBarriers(nodes);

	ASSERT_EQ(plan.nodes.size(), 2u);
	ASSERT_EQ(plan.nodes[0].passBefore.images.size(), 1u);
	EXPECT_EQ(plan.nodes[0].passBefore.images[0].image, &shadowMap);
	EXPECT_EQ(plan.nodes[0].passBefore.images[0].before, ImageState::Undefined);
	EXPECT_EQ(plan.nodes[0].passBefore.images[0].after, ImageState::DepthAttachment);
	EXPECT_FALSE(plan.nodes[0].passBefore.images[0].clearAfter.has_value());

	ASSERT_EQ(plan.nodes[1].passBefore.images.size(), 1u);
	EXPECT_EQ(plan.nodes[1].passBefore.images[0].image, &shadowMap);
	EXPECT_EQ(plan.nodes[1].passBefore.images[0].before, ImageState::DepthAttachment);
	EXPECT_EQ(plan.nodes[1].passBefore.images[0].after, ImageState::DepthShaderRead);
	EXPECT_TRUE(containsPred(plan.nodes[1].workPredecessors, 0));
	EXPECT_FALSE(containsPred(plan.nodes[1].workPredecessors, 1));
	EXPECT_TRUE(plan.nodes[1].barrierPredecessors.empty());

	const auto finalState = plan.finalImageStates.find(&shadowMap);
	ASSERT_NE(finalState, plan.finalImageStates.end());
	EXPECT_EQ(finalState->second, ImageState::DepthShaderRead);
}

TEST_F(GraphBarrierPlanner, ReadFanOutSharesTransition)
{
	if (!m_hasVulkan)
		GTEST_SKIP() << "No Vulkan-capable GPU found.";

	Image image = makeColorImage();

	GraphNodeAccess writer;
	writer.images.push_back(makeImageAccess(&image, GraphImageUsage::StorageWrite));
	GraphNodeAccess reader1;
	reader1.images.push_back(makeImageAccess(&image, GraphImageUsage::SampledRead));
	GraphNodeAccess reader2;
	reader2.images.push_back(makeImageAccess(&image, GraphImageUsage::SampledRead));

	const std::vector<GraphNodeAccess> nodes = {writer, reader1, reader2};
	const GraphBarrierPlan plan = PlanGraphBarriers(nodes);

	ASSERT_EQ(plan.nodes.size(), 3u);
	ASSERT_EQ(plan.nodes[1].passBefore.images.size(), 1u);
	EXPECT_EQ(plan.nodes[1].passBefore.images[0].before, ImageState::ShaderWrite);
	EXPECT_EQ(plan.nodes[1].passBefore.images[0].after, ImageState::ColorShaderRead);

	EXPECT_TRUE(plan.nodes[2].passBefore.images.empty());
	EXPECT_TRUE(plan.nodes[2].passAfter.images.empty());
	EXPECT_TRUE(containsPred(plan.nodes[2].workPredecessors, 0));
	EXPECT_FALSE(containsPred(plan.nodes[2].workPredecessors, 1));
	ASSERT_EQ(plan.nodes[2].barrierPredecessors.size(), 1u);
	EXPECT_EQ(plan.nodes[2].barrierPredecessors[0], 1u);

	const auto finalState = plan.finalImageStates.find(&image);
	ASSERT_NE(finalState, plan.finalImageStates.end());
	EXPECT_EQ(finalState->second, ImageState::ColorShaderRead);
}

TEST_F(GraphBarrierPlanner, WriteAfterReadersWaitsAll)
{
	if (!m_hasVulkan)
		GTEST_SKIP() << "No Vulkan-capable GPU found.";

	Image image = makeColorImage();

	GraphNodeAccess writer0;
	writer0.images.push_back(makeImageAccess(&image, GraphImageUsage::StorageWrite));
	GraphNodeAccess reader1;
	reader1.images.push_back(makeImageAccess(&image, GraphImageUsage::SampledRead));
	GraphNodeAccess reader2;
	reader2.images.push_back(makeImageAccess(&image, GraphImageUsage::SampledRead));
	GraphNodeAccess writer3;
	writer3.images.push_back(makeImageAccess(&image, GraphImageUsage::StorageWrite));

	const std::vector<GraphNodeAccess> nodes = {writer0, reader1, reader2, writer3};
	const GraphBarrierPlan plan = PlanGraphBarriers(nodes);

	ASSERT_EQ(plan.nodes.size(), 4u);
	ASSERT_EQ(plan.nodes[3].passBefore.images.size(), 1u);
	EXPECT_EQ(plan.nodes[3].passBefore.images[0].before, ImageState::ColorShaderRead);
	EXPECT_EQ(plan.nodes[3].passBefore.images[0].after, ImageState::ShaderWrite);
	EXPECT_TRUE(containsPred(plan.nodes[3].workPredecessors, 0));
	EXPECT_TRUE(containsPred(plan.nodes[3].workPredecessors, 1));
	EXPECT_TRUE(containsPred(plan.nodes[3].workPredecessors, 2));
	EXPECT_TRUE(plan.nodes[3].barrierPredecessors.empty());

	const auto finalState = plan.finalImageStates.find(&image);
	ASSERT_NE(finalState, plan.finalImageStates.end());
	EXPECT_EQ(finalState->second, ImageState::ShaderWrite);
}

TEST_F(GraphBarrierPlanner, SameStateWriteEmitsBarrier)
{
	if (!m_hasVulkan)
		GTEST_SKIP() << "No Vulkan-capable GPU found.";

	Image image = makeColorImage();

	GraphNodeAccess writer0;
	writer0.images.push_back(makeImageAccess(&image, GraphImageUsage::ColorAttachment));
	GraphNodeAccess writer1;
	writer1.images.push_back(makeImageAccess(&image, GraphImageUsage::ColorAttachment));

	const std::vector<GraphNodeAccess> nodes = {writer0, writer1};
	const GraphBarrierPlan plan = PlanGraphBarriers(nodes);

	ASSERT_EQ(plan.nodes.size(), 2u);
	ASSERT_EQ(plan.nodes[0].passBefore.images.size(), 1u);
	EXPECT_EQ(plan.nodes[0].passBefore.images[0].before, ImageState::Undefined);
	EXPECT_EQ(plan.nodes[0].passBefore.images[0].after, ImageState::ColorAttachment);

	ASSERT_EQ(plan.nodes[1].passBefore.images.size(), 1u);
	EXPECT_EQ(plan.nodes[1].passBefore.images[0].before, ImageState::ColorAttachment);
	EXPECT_EQ(plan.nodes[1].passBefore.images[0].after, ImageState::ColorAttachment);
	EXPECT_TRUE(containsPred(plan.nodes[1].workPredecessors, 0));
}

TEST_F(GraphBarrierPlanner, ClearWhenUndefinedEmitsClearThenTransition)
{
	if (!m_hasVulkan)
		GTEST_SKIP() << "No Vulkan-capable GPU found.";

	Image image = makeColorImage();
	ASSERT_EQ(image.State(), ImageState::Undefined);

	const std::array<float, 4> black = {0.0f, 0.0f, 0.0f, 1.0f};
	GraphImageAccess access = makeImageAccess(&image, GraphImageUsage::SampledRead);
	access.clearWhenUndefined = vk::ClearColorValue(black);

	GraphNodeAccess reader;
	reader.images.push_back(access);

	const std::vector<GraphNodeAccess> nodes = {reader};
	const GraphBarrierPlan plan = PlanGraphBarriers(nodes);

	ASSERT_EQ(plan.nodes.size(), 1u);
	ASSERT_EQ(plan.nodes[0].passBefore.images.size(), 2u);

	const GraphImageBarrierOp& clearOp = plan.nodes[0].passBefore.images[0];
	EXPECT_EQ(clearOp.image, &image);
	EXPECT_EQ(clearOp.before, ImageState::Undefined);
	EXPECT_EQ(clearOp.after, ImageState::TransferDst);
	ASSERT_TRUE(clearOp.clearAfter.has_value());
	for (int i = 0; i < 4; ++i)
		EXPECT_FLOAT_EQ(clearOp.clearAfter->float32[i], black[i]);

	const GraphImageBarrierOp& transitionOp = plan.nodes[0].passBefore.images[1];
	EXPECT_EQ(transitionOp.image, &image);
	EXPECT_EQ(transitionOp.before, ImageState::TransferDst);
	EXPECT_EQ(transitionOp.after, ImageState::ColorShaderRead);
	EXPECT_FALSE(transitionOp.clearAfter.has_value());

	// Explicit emission does not mutate tracked state; commit does.
	auto& cmd = BeginCmd();
	EmitGraphPhaseOps(*cmd, plan.nodes[0].passBefore);
	EndSubmitWait(cmd);
	EXPECT_EQ(image.State(), ImageState::Undefined);

	CommitGraphBarrierPlan(plan);
	EXPECT_EQ(image.State(), ImageState::ColorShaderRead);
}

TEST_F(GraphBarrierPlanner, DifferentReadStatesSerialize)
{
	if (!m_hasVulkan)
		GTEST_SKIP() << "No Vulkan-capable GPU found.";

	Image image = makeColorImage();
	Barrier::SetState(image, ImageState::ColorShaderRead);

	GraphNodeAccess colorReader;
	colorReader.images.push_back(makeImageAccess(&image, GraphImageUsage::SampledRead));
	GraphNodeAccess depthReader;
	depthReader.images.push_back(makeImageAccess(&image, GraphImageUsage::DepthSampledRead));

	const std::vector<GraphNodeAccess> nodes = {colorReader, depthReader};
	const GraphBarrierPlan plan = PlanGraphBarriers(nodes);

	ASSERT_EQ(plan.nodes.size(), 2u);
	EXPECT_TRUE(plan.nodes[0].passBefore.images.empty());

	ASSERT_EQ(plan.nodes[1].passBefore.images.size(), 1u);
	EXPECT_EQ(plan.nodes[1].passBefore.images[0].before, ImageState::ColorShaderRead);
	EXPECT_EQ(plan.nodes[1].passBefore.images[0].after, ImageState::DepthShaderRead);
	EXPECT_TRUE(containsPred(plan.nodes[1].workPredecessors, 0));
	EXPECT_TRUE(plan.nodes[1].barrierPredecessors.empty());

	const auto finalState = plan.finalImageStates.find(&image);
	ASSERT_NE(finalState, plan.finalImageStates.end());
	EXPECT_EQ(finalState->second, ImageState::DepthShaderRead);
}

TEST_F(GraphBarrierPlanner, BufferHostWriteAndExternalWriteSources)
{
	if (!m_hasVulkan)
		GTEST_SKIP() << "No Vulkan-capable GPU found.";

	GPUBuffer hostBuffer = makeBuffer();
	GraphNodeAccess hostWrite;
	hostWrite.buffers.push_back(
		makeBufferAccess(&hostBuffer, GraphBufferUsage::HostWrite));
	GraphNodeAccess hostRead;
	hostRead.buffers.push_back(
		makeBufferAccess(&hostBuffer, GraphBufferUsage::TransferRead));

	const std::vector<GraphNodeAccess> hostNodes = {hostWrite, hostRead};
	const GraphBarrierPlan hostPlan = PlanGraphBarriers(hostNodes);

	ASSERT_EQ(hostPlan.nodes.size(), 2u);
	EXPECT_TRUE(hostPlan.nodes[0].passBefore.buffers.empty());
	EXPECT_TRUE(hostPlan.nodes[0].passBefore.images.empty());
	ASSERT_EQ(hostPlan.nodes[1].passBefore.buffers.size(), 1u);
	EXPECT_EQ(hostPlan.nodes[1].passBefore.buffers[0].buffer, &hostBuffer);
	EXPECT_EQ(hostPlan.nodes[1].passBefore.buffers[0].before, BufferState::HostWrite);
	EXPECT_EQ(hostPlan.nodes[1].passBefore.buffers[0].after, BufferState::TransferSrc);
	const auto hostFinal = hostPlan.finalBufferStates.find(&hostBuffer);
	ASSERT_NE(hostFinal, hostPlan.finalBufferStates.end());
	EXPECT_EQ(hostFinal->second, BufferState::TransferSrc);

	auto& cmd = BeginCmd();
	EmitGraphPhaseOps(*cmd, hostPlan.nodes[1].passBefore);
	EndSubmitWait(cmd);
	CommitGraphBarrierPlan(hostPlan);
	EXPECT_EQ(hostBuffer.State(), BufferState::TransferSrc);

	GPUBuffer externalBuffer = makeBuffer();
	Barrier::SetState(externalBuffer, BufferState::TransferSrc);

	GraphNodeAccess externalWrite;
	externalWrite.buffers.push_back(
		makeBufferAccess(&externalBuffer, GraphBufferUsage::ExternalWrite));
	GraphNodeAccess externalRead;
	externalRead.buffers.push_back(
		makeBufferAccess(&externalBuffer, GraphBufferUsage::TransferRead));

	const std::vector<GraphNodeAccess> externalNodes = {externalWrite, externalRead};
	const GraphBarrierPlan externalPlan = PlanGraphBarriers(externalNodes);

	ASSERT_EQ(externalPlan.nodes.size(), 2u);
	EXPECT_TRUE(externalPlan.nodes[0].passBefore.buffers.empty());
	ASSERT_EQ(externalPlan.nodes[1].passBefore.buffers.size(), 1u);
	EXPECT_EQ(externalPlan.nodes[1].passBefore.buffers[0].before, BufferState::TransferSrc);
	EXPECT_EQ(externalPlan.nodes[1].passBefore.buffers[0].after, BufferState::TransferSrc);
	const auto externalFinal = externalPlan.finalBufferStates.find(&externalBuffer);
	ASSERT_NE(externalFinal, externalPlan.finalBufferStates.end());
	EXPECT_EQ(externalFinal->second, BufferState::TransferSrc);
}

TEST_F(GraphBarrierPlanner, ShaderReadBufferAccessTracksState)
{
	if (!m_hasVulkan)
		GTEST_SKIP() << "No Vulkan-capable GPU found.";

	GPUBuffer readBuffer = makeBuffer();
	GraphNodeAccess shaderReader;
	shaderReader.buffers.push_back(
		makeBufferAccess(&readBuffer, GraphBufferUsage::ShaderRead));

	const std::vector<GraphNodeAccess> readNodes = {shaderReader};
	const GraphBarrierPlan readPlan = PlanGraphBarriers(readNodes);

	ASSERT_EQ(readPlan.nodes.size(), 1u);
	ASSERT_EQ(readPlan.nodes[0].passBefore.buffers.size(), 1u);
	EXPECT_EQ(readPlan.nodes[0].passBefore.buffers[0].before, BufferState::Undefined);
	EXPECT_EQ(readPlan.nodes[0].passBefore.buffers[0].after, BufferState::ShaderRead);
	const auto readFinal = readPlan.finalBufferStates.find(&readBuffer);
	ASSERT_NE(readFinal, readPlan.finalBufferStates.end());
	EXPECT_EQ(readFinal->second, BufferState::ShaderRead);

	GPUBuffer writeBuffer = makeBuffer();
	GraphNodeAccess writer;
	writer.buffers.push_back(
		makeBufferAccess(&writeBuffer, GraphBufferUsage::TransferWrite));
	GraphNodeAccess reader;
	reader.buffers.push_back(
		makeBufferAccess(&writeBuffer, GraphBufferUsage::ShaderRead));

	const std::vector<GraphNodeAccess> chainNodes = {writer, reader};
	const GraphBarrierPlan chainPlan = PlanGraphBarriers(chainNodes);

	ASSERT_EQ(chainPlan.nodes.size(), 2u);
	ASSERT_EQ(chainPlan.nodes[0].passBefore.buffers.size(), 1u);
	EXPECT_EQ(chainPlan.nodes[0].passBefore.buffers[0].before, BufferState::Undefined);
	EXPECT_EQ(chainPlan.nodes[0].passBefore.buffers[0].after, BufferState::TransferDst);
	ASSERT_EQ(chainPlan.nodes[1].passBefore.buffers.size(), 1u);
	EXPECT_EQ(chainPlan.nodes[1].passBefore.buffers[0].before, BufferState::TransferDst);
	EXPECT_EQ(chainPlan.nodes[1].passBefore.buffers[0].after, BufferState::ShaderRead);
	EXPECT_TRUE(containsPred(chainPlan.nodes[1].workPredecessors, 0));
	const auto chainFinal = chainPlan.finalBufferStates.find(&writeBuffer);
	ASSERT_NE(chainFinal, chainPlan.finalBufferStates.end());
	EXPECT_EQ(chainFinal->second, BufferState::ShaderRead);
}

TEST_F(GraphBarrierPlanner, NeuralPhasesStayInTheirPhase)
{
	if (!m_hasVulkan)
		GTEST_SKIP() << "No Vulkan-capable GPU found.";

	Image image = makeColorImage();
	GPUBuffer buffer = makeBuffer();

	GraphNodeAccess node;
	node.images.push_back(makeImageAccess(&image, GraphImageUsage::SampledRead,
	                                      GraphAccessPhase::NeuralRead,
	                                      GraphAccessTiming::Before));
	node.images.push_back(makeImageAccess(&image, GraphImageUsage::StorageWrite,
	                                      GraphAccessPhase::NeuralWrite,
	                                      GraphAccessTiming::Before));
	node.images.push_back(makeImageAccess(&image, GraphImageUsage::TransferWrite,
	                                      GraphAccessPhase::NeuralWrite,
	                                      GraphAccessTiming::After));
	node.buffers.push_back(makeBufferAccess(&buffer, GraphBufferUsage::TransferRead,
	                                        GraphAccessPhase::NeuralRead,
	                                        GraphAccessTiming::After));

	const std::vector<GraphNodeAccess> nodes = {node};
	const GraphBarrierPlan plan = PlanGraphBarriers(nodes);

	ASSERT_EQ(plan.nodes.size(), 1u);
	const GraphNodeBarrierPlan& nodePlan = plan.nodes[0];

	EXPECT_TRUE(nodePlan.passBefore.images.empty());
	EXPECT_TRUE(nodePlan.passBefore.buffers.empty());
	EXPECT_TRUE(nodePlan.passAfter.images.empty());
	EXPECT_TRUE(nodePlan.passAfter.buffers.empty());

	ASSERT_EQ(nodePlan.neuralReadBefore.images.size(), 1u);
	EXPECT_EQ(nodePlan.neuralReadBefore.images[0].before, ImageState::Undefined);
	EXPECT_EQ(nodePlan.neuralReadBefore.images[0].after, ImageState::ColorShaderRead);
	EXPECT_TRUE(nodePlan.neuralReadBefore.buffers.empty());

	ASSERT_EQ(nodePlan.neuralReadAfter.buffers.size(), 1u);
	EXPECT_EQ(nodePlan.neuralReadAfter.buffers[0].before, BufferState::Undefined);
	EXPECT_EQ(nodePlan.neuralReadAfter.buffers[0].after, BufferState::TransferSrc);
	EXPECT_TRUE(nodePlan.neuralReadAfter.images.empty());

	ASSERT_EQ(nodePlan.neuralWriteBefore.images.size(), 1u);
	EXPECT_EQ(nodePlan.neuralWriteBefore.images[0].before, ImageState::ColorShaderRead);
	EXPECT_EQ(nodePlan.neuralWriteBefore.images[0].after, ImageState::ShaderWrite);

	ASSERT_EQ(nodePlan.neuralWriteAfter.images.size(), 1u);
	EXPECT_EQ(nodePlan.neuralWriteAfter.images[0].before, ImageState::ShaderWrite);
	EXPECT_EQ(nodePlan.neuralWriteAfter.images[0].after, ImageState::TransferDst);
	EXPECT_TRUE(nodePlan.neuralWriteAfter.buffers.empty());

	const auto imageFinal = plan.finalImageStates.find(&image);
	ASSERT_NE(imageFinal, plan.finalImageStates.end());
	EXPECT_EQ(imageFinal->second, ImageState::TransferDst);
	const auto bufferFinal = plan.finalBufferStates.find(&buffer);
	ASSERT_NE(bufferFinal, plan.finalBufferStates.end());
	EXPECT_EQ(bufferFinal->second, BufferState::TransferSrc);
}

TEST_F(GraphBarrierPlanner, NeuralHostReadUsesReadAfterPhase)
{
	if (!m_hasVulkan)
		GTEST_SKIP() << "No Vulkan-capable GPU found.";

	GPUBuffer buffer = makeBuffer();
	GraphNodeAccess node;
	node.buffers.push_back(makeBufferAccess(&buffer, GraphBufferUsage::TransferWrite,
	                                        GraphAccessPhase::NeuralRead,
	                                        GraphAccessTiming::Before));
	node.buffers.push_back(makeBufferAccess(&buffer, GraphBufferUsage::HostRead,
	                                        GraphAccessPhase::NeuralRead,
	                                        GraphAccessTiming::After));

	const std::vector<GraphNodeAccess> nodes = {node};
	const GraphBarrierPlan plan = PlanGraphBarriers(nodes);

	ASSERT_EQ(plan.nodes.size(), 1u);
	const GraphNodeBarrierPlan& nodePlan = plan.nodes[0];

	EXPECT_TRUE(nodePlan.passBefore.buffers.empty());
	EXPECT_TRUE(nodePlan.passAfter.buffers.empty());
	EXPECT_TRUE(nodePlan.neuralReadAfter.images.empty());

	ASSERT_EQ(nodePlan.neuralReadBefore.buffers.size(), 1u);
	EXPECT_EQ(nodePlan.neuralReadBefore.buffers[0].before, BufferState::Undefined);
	EXPECT_EQ(nodePlan.neuralReadBefore.buffers[0].after, BufferState::TransferDst);

	ASSERT_EQ(nodePlan.neuralReadAfter.buffers.size(), 1u);
	EXPECT_EQ(nodePlan.neuralReadAfter.buffers[0].before, BufferState::TransferDst);
	EXPECT_EQ(nodePlan.neuralReadAfter.buffers[0].after, BufferState::HostRead);

	EXPECT_TRUE(nodePlan.workPredecessors.empty());
	EXPECT_TRUE(nodePlan.barrierPredecessors.empty());

	const auto finalState = plan.finalBufferStates.find(&buffer);
	ASSERT_NE(finalState, plan.finalBufferStates.end());
	EXPECT_EQ(finalState->second, BufferState::HostRead);
}

TEST_F(GraphBarrierPlanner, ExternalWriteForcesOutputBarrier)
{
	if (!m_hasVulkan)
		GTEST_SKIP() << "No Vulkan-capable GPU found.";

	Image outputImage = makeColorImage();
	GPUBuffer outputBuffer = makeBuffer();
	Barrier::SetState(outputBuffer, BufferState::TransferSrc);

	GraphNodeAccess neuralWrite;
	neuralWrite.images.push_back(makeImageAccess(&outputImage, GraphImageUsage::TransferWrite,
	                                             GraphAccessPhase::NeuralWrite,
	                                             GraphAccessTiming::Before));
	neuralWrite.buffers.push_back(makeBufferAccess(&outputBuffer,
	                                               GraphBufferUsage::ExternalWrite,
	                                               GraphAccessPhase::NeuralWrite,
	                                               GraphAccessTiming::Before));
	neuralWrite.buffers.push_back(makeBufferAccess(&outputBuffer,
	                                               GraphBufferUsage::TransferRead,
	                                               GraphAccessPhase::NeuralWrite,
	                                               GraphAccessTiming::Before));

	const std::vector<GraphNodeAccess> nodes = {neuralWrite};
	const GraphBarrierPlan plan = PlanGraphBarriers(nodes);

	ASSERT_EQ(plan.nodes.size(), 1u);
	const GraphNodeBarrierPlan& nodePlan = plan.nodes[0];

	ASSERT_EQ(nodePlan.neuralWriteBefore.images.size(), 1u);
	EXPECT_EQ(nodePlan.neuralWriteBefore.images[0].before, ImageState::Undefined);
	EXPECT_EQ(nodePlan.neuralWriteBefore.images[0].after, ImageState::TransferDst);

	ASSERT_EQ(nodePlan.neuralWriteBefore.buffers.size(), 1u);
	EXPECT_EQ(nodePlan.neuralWriteBefore.buffers[0].before, BufferState::TransferSrc);
	EXPECT_EQ(nodePlan.neuralWriteBefore.buffers[0].after, BufferState::TransferSrc);

	const auto bufferFinal = plan.finalBufferStates.find(&outputBuffer);
	ASSERT_NE(bufferFinal, plan.finalBufferStates.end());
	EXPECT_EQ(bufferFinal->second, BufferState::TransferSrc);
	const auto imageFinal = plan.finalImageStates.find(&outputImage);
	ASSERT_NE(imageFinal, plan.finalImageStates.end());
	EXPECT_EQ(imageFinal->second, ImageState::TransferDst);

	auto& cmd = BeginCmd();
	EmitGraphPhaseOps(*cmd, nodePlan.neuralWriteBefore);
	EndSubmitWait(cmd);
	CommitGraphBarrierPlan(plan);
	EXPECT_EQ(outputBuffer.State(), BufferState::TransferSrc);
	EXPECT_EQ(outputImage.State(), ImageState::TransferDst);
}

TEST_F(GraphBarrierPlanner, MultiPortNeuralPhasesStayInTheirPhase)
{
	if (!m_hasVulkan)
		GTEST_SKIP() << "No Vulkan-capable GPU found.";

	Image inputColor = makeColorImage();
	Image inputMask = makeColorImage();
	Image outputColor = makeColorImage();
	Image outputMask = makeColorImage();
	GPUBuffer inputColorBuffer = makeBuffer();
	GPUBuffer inputMaskBuffer = makeBuffer();
	GPUBuffer outputColorBuffer = makeBuffer();
	GPUBuffer outputMaskBuffer = makeBuffer();

	GraphNodeAccess node;
	node.images.push_back(makeImageAccess(&inputColor, GraphImageUsage::TransferRead,
	                                      GraphAccessPhase::NeuralRead));
	node.images.push_back(makeImageAccess(&inputMask, GraphImageUsage::TransferRead,
	                                      GraphAccessPhase::NeuralRead));
	node.images.push_back(makeImageAccess(&outputColor, GraphImageUsage::TransferWrite,
	                                      GraphAccessPhase::NeuralWrite));
	node.images.push_back(makeImageAccess(&outputMask, GraphImageUsage::TransferWrite,
	                                      GraphAccessPhase::NeuralWrite));
	node.buffers.push_back(makeBufferAccess(&inputColorBuffer, GraphBufferUsage::TransferWrite,
	                                        GraphAccessPhase::NeuralRead,
	                                        GraphAccessTiming::Before));
	node.buffers.push_back(makeBufferAccess(&inputColorBuffer, GraphBufferUsage::HostRead,
	                                        GraphAccessPhase::NeuralRead,
	                                        GraphAccessTiming::After));
	node.buffers.push_back(makeBufferAccess(&inputMaskBuffer, GraphBufferUsage::TransferWrite,
	                                        GraphAccessPhase::NeuralRead,
	                                        GraphAccessTiming::Before));
	node.buffers.push_back(makeBufferAccess(&inputMaskBuffer, GraphBufferUsage::HostRead,
	                                        GraphAccessPhase::NeuralRead,
	                                        GraphAccessTiming::After));
	node.buffers.push_back(makeBufferAccess(&outputColorBuffer, GraphBufferUsage::HostWrite,
	                                        GraphAccessPhase::NeuralWrite,
	                                        GraphAccessTiming::Before));
	node.buffers.push_back(makeBufferAccess(&outputColorBuffer, GraphBufferUsage::TransferRead,
	                                        GraphAccessPhase::NeuralWrite,
	                                        GraphAccessTiming::Before));
	node.buffers.push_back(makeBufferAccess(&outputMaskBuffer, GraphBufferUsage::HostWrite,
	                                        GraphAccessPhase::NeuralWrite,
	                                        GraphAccessTiming::Before));
	node.buffers.push_back(makeBufferAccess(&outputMaskBuffer, GraphBufferUsage::TransferRead,
	                                        GraphAccessPhase::NeuralWrite,
	                                        GraphAccessTiming::Before));

	GraphNodeAccess grouped = node;
	GroupGraphAccessesByPhase(grouped);
	ASSERT_EQ(grouped.images.size(), 4u);
	EXPECT_EQ(grouped.images[0].phase, GraphAccessPhase::NeuralRead);
	EXPECT_EQ(grouped.images[1].phase, GraphAccessPhase::NeuralRead);
	EXPECT_EQ(grouped.images[2].phase, GraphAccessPhase::NeuralWrite);
	EXPECT_EQ(grouped.images[3].phase, GraphAccessPhase::NeuralWrite);
	ASSERT_EQ(grouped.buffers.size(), 8u);
	EXPECT_EQ(grouped.buffers[0].phase, GraphAccessPhase::NeuralRead);
	EXPECT_EQ(grouped.buffers[1].phase, GraphAccessPhase::NeuralRead);
	EXPECT_EQ(grouped.buffers[2].phase, GraphAccessPhase::NeuralRead);
	EXPECT_EQ(grouped.buffers[3].phase, GraphAccessPhase::NeuralRead);
	EXPECT_EQ(grouped.buffers[4].phase, GraphAccessPhase::NeuralWrite);
	EXPECT_EQ(grouped.buffers[5].phase, GraphAccessPhase::NeuralWrite);
	EXPECT_EQ(grouped.buffers[6].phase, GraphAccessPhase::NeuralWrite);
	EXPECT_EQ(grouped.buffers[7].phase, GraphAccessPhase::NeuralWrite);

	const std::vector<GraphNodeAccess> nodes = {grouped};
	const GraphBarrierPlan plan = PlanGraphBarriers(nodes);
	ASSERT_EQ(plan.nodes.size(), 1u);
	const GraphNodeBarrierPlan& nodePlan = plan.nodes[0];
	EXPECT_TRUE(nodePlan.passBefore.images.empty());
	EXPECT_TRUE(nodePlan.passAfter.images.empty());
	EXPECT_TRUE(nodePlan.passBefore.buffers.empty());
	EXPECT_TRUE(nodePlan.passAfter.buffers.empty());

	ASSERT_EQ(nodePlan.neuralReadBefore.images.size(), 2u);
	EXPECT_EQ(nodePlan.neuralReadBefore.images[0].image, &inputColor);
	EXPECT_EQ(nodePlan.neuralReadBefore.images[0].after, ImageState::TransferSrc);
	EXPECT_EQ(nodePlan.neuralReadBefore.images[1].image, &inputMask);
	EXPECT_EQ(nodePlan.neuralReadBefore.images[1].after, ImageState::TransferSrc);
	ASSERT_EQ(nodePlan.neuralReadBefore.buffers.size(), 2u);
	EXPECT_EQ(nodePlan.neuralReadBefore.buffers[0].after, BufferState::TransferDst);
	EXPECT_EQ(nodePlan.neuralReadBefore.buffers[1].after, BufferState::TransferDst);
	ASSERT_EQ(nodePlan.neuralReadAfter.buffers.size(), 2u);
	EXPECT_EQ(nodePlan.neuralReadAfter.buffers[0].before, BufferState::TransferDst);
	EXPECT_EQ(nodePlan.neuralReadAfter.buffers[0].after, BufferState::HostRead);
	EXPECT_EQ(nodePlan.neuralReadAfter.buffers[1].before, BufferState::TransferDst);
	EXPECT_EQ(nodePlan.neuralReadAfter.buffers[1].after, BufferState::HostRead);
	ASSERT_EQ(nodePlan.neuralWriteBefore.images.size(), 2u);
	EXPECT_EQ(nodePlan.neuralWriteBefore.images[0].image, &outputColor);
	EXPECT_EQ(nodePlan.neuralWriteBefore.images[0].after, ImageState::TransferDst);
	EXPECT_EQ(nodePlan.neuralWriteBefore.images[1].image, &outputMask);
	EXPECT_EQ(nodePlan.neuralWriteBefore.images[1].after, ImageState::TransferDst);
	ASSERT_EQ(nodePlan.neuralWriteBefore.buffers.size(), 2u);
	EXPECT_EQ(nodePlan.neuralWriteBefore.buffers[0].before, BufferState::HostWrite);
	EXPECT_EQ(nodePlan.neuralWriteBefore.buffers[0].after, BufferState::TransferSrc);
	EXPECT_EQ(nodePlan.neuralWriteBefore.buffers[1].before, BufferState::HostWrite);
	EXPECT_EQ(nodePlan.neuralWriteBefore.buffers[1].after, BufferState::TransferSrc);
	EXPECT_TRUE(nodePlan.neuralWriteAfter.images.empty());
	EXPECT_TRUE(nodePlan.neuralWriteAfter.buffers.empty());

	const auto imageFinal = plan.finalImageStates;
	EXPECT_EQ(imageFinal.at(&inputColor), ImageState::TransferSrc);
	EXPECT_EQ(imageFinal.at(&inputMask), ImageState::TransferSrc);
	EXPECT_EQ(imageFinal.at(&outputColor), ImageState::TransferDst);
	EXPECT_EQ(imageFinal.at(&outputMask), ImageState::TransferDst);
	const auto bufferFinal = plan.finalBufferStates;
	EXPECT_EQ(bufferFinal.at(&inputColorBuffer), BufferState::HostRead);
	EXPECT_EQ(bufferFinal.at(&inputMaskBuffer), BufferState::HostRead);
	EXPECT_EQ(bufferFinal.at(&outputColorBuffer), BufferState::TransferSrc);
	EXPECT_EQ(bufferFinal.at(&outputMaskBuffer), BufferState::TransferSrc);
}

TEST_F(GraphBarrierPlanner, ExternalReadTransitionsAndForcesFollowingReadBarrier)
{
	if (!m_hasVulkan)
		GTEST_SKIP() << "No Vulkan-capable GPU found.";

	GPUBuffer buffer = makeBuffer();
	GraphNodeAccess writer;
	writer.buffers.push_back(makeBufferAccess(&buffer, GraphBufferUsage::TransferWrite));
	GraphNodeAccess externalRead;
	externalRead.buffers.push_back(makeBufferAccess(&buffer, GraphBufferUsage::ExternalRead,
	                                                GraphAccessPhase::NeuralRead,
	                                                GraphAccessTiming::Before));
	GraphNodeAccess followingRead;
	followingRead.buffers.push_back(makeBufferAccess(&buffer, GraphBufferUsage::ShaderRead,
	                                                 GraphAccessPhase::Pass));

	const std::vector<GraphNodeAccess> nodes = {writer, externalRead, followingRead};
	const GraphBarrierPlan plan = PlanGraphBarriers(nodes);

	ASSERT_EQ(plan.nodes.size(), 3u);
	ASSERT_EQ(plan.nodes[0].passBefore.buffers.size(), 1u);
	EXPECT_EQ(plan.nodes[0].passBefore.buffers[0].before, BufferState::Undefined);
	EXPECT_EQ(plan.nodes[0].passBefore.buffers[0].after, BufferState::TransferDst);

	ASSERT_EQ(plan.nodes[1].neuralReadBefore.buffers.size(), 1u);
	EXPECT_EQ(plan.nodes[1].neuralReadBefore.buffers[0].buffer, &buffer);
	EXPECT_EQ(plan.nodes[1].neuralReadBefore.buffers[0].before, BufferState::TransferDst);
	EXPECT_EQ(plan.nodes[1].neuralReadBefore.buffers[0].after, BufferState::General);
	EXPECT_TRUE(containsPred(plan.nodes[1].workPredecessors, 0u));
	EXPECT_TRUE(plan.nodes[1].passBefore.buffers.empty());
	EXPECT_TRUE(plan.nodes[1].passAfter.buffers.empty());

	ASSERT_EQ(plan.nodes[2].passBefore.buffers.size(), 1u);
	EXPECT_EQ(plan.nodes[2].passBefore.buffers[0].buffer, &buffer);
	EXPECT_EQ(plan.nodes[2].passBefore.buffers[0].before, BufferState::General);
	EXPECT_EQ(plan.nodes[2].passBefore.buffers[0].after, BufferState::ShaderRead);
	EXPECT_TRUE(containsPred(plan.nodes[2].workPredecessors, 0u));
	EXPECT_TRUE(containsPred(plan.nodes[2].workPredecessors, 1u));

	const auto finalState = plan.finalBufferStates.find(&buffer);
	ASSERT_NE(finalState, plan.finalBufferStates.end());
	EXPECT_EQ(finalState->second, BufferState::ShaderRead);

	// An ExternalRead on an already-General buffer still emits a visibility
	// barrier, and a second external read is ordered behind it.
	GPUBuffer generalBuffer = makeBuffer();
	Barrier::SetState(generalBuffer, BufferState::General);
	GraphNodeAccess firstExternal;
	firstExternal.buffers.push_back(makeBufferAccess(&generalBuffer,
	                                                 GraphBufferUsage::ExternalRead,
	                                                 GraphAccessPhase::NeuralRead,
	                                                 GraphAccessTiming::Before));
	GraphNodeAccess secondExternal;
	secondExternal.buffers.push_back(makeBufferAccess(&generalBuffer,
	                                                  GraphBufferUsage::ExternalRead,
	                                                  GraphAccessPhase::NeuralRead,
	                                                  GraphAccessTiming::Before));
	const std::vector<GraphNodeAccess> repeated = {firstExternal, secondExternal};
	const GraphBarrierPlan repeatedPlan = PlanGraphBarriers(repeated);
	ASSERT_EQ(repeatedPlan.nodes[0].neuralReadBefore.buffers.size(), 1u);
	EXPECT_EQ(repeatedPlan.nodes[0].neuralReadBefore.buffers[0].before, BufferState::General);
	EXPECT_EQ(repeatedPlan.nodes[0].neuralReadBefore.buffers[0].after, BufferState::General);
	ASSERT_EQ(repeatedPlan.nodes[1].neuralReadBefore.buffers.size(), 1u);
	EXPECT_EQ(repeatedPlan.nodes[1].neuralReadBefore.buffers[0].before, BufferState::General);
	EXPECT_EQ(repeatedPlan.nodes[1].neuralReadBefore.buffers[0].after, BufferState::General);
	EXPECT_TRUE(containsPred(repeatedPlan.nodes[1].workPredecessors, 0u));
}

TEST_F(GraphBarrierPlanner, HostReadOnHostVisibleStorageTransitionsInNeuralRead)
{
	if (!m_hasVulkan)
		GTEST_SKIP() << "No Vulkan-capable GPU found.";

	CPUBuffer buffer(*m_device, PhysicalDevice(), 128,
	                 vk::BufferUsageFlagBits::eStorageBuffer |
	                     vk::BufferUsageFlagBits::eTransferSrc |
	                     vk::BufferUsageFlagBits::eTransferDst,
	                 "HostStorageBarrier");
	ASSERT_EQ(buffer.State(), BufferState::HostWrite);

	GraphNodeAccess node;
	node.buffers.push_back(makeBufferAccess(&buffer, GraphBufferUsage::TransferWrite,
	                                        GraphAccessPhase::NeuralRead,
	                                        GraphAccessTiming::Before));
	node.buffers.push_back(makeBufferAccess(&buffer, GraphBufferUsage::HostRead,
	                                        GraphAccessPhase::NeuralRead,
	                                        GraphAccessTiming::After));
	const std::vector<GraphNodeAccess> nodes = {node};
	const GraphBarrierPlan plan = PlanGraphBarriers(nodes);

	ASSERT_EQ(plan.nodes.size(), 1u);
	const GraphNodeBarrierPlan& nodePlan = plan.nodes[0];
	ASSERT_EQ(nodePlan.neuralReadBefore.buffers.size(), 1u);
	EXPECT_EQ(nodePlan.neuralReadBefore.buffers[0].buffer, &buffer);
	EXPECT_EQ(nodePlan.neuralReadBefore.buffers[0].before, BufferState::HostWrite);
	EXPECT_EQ(nodePlan.neuralReadBefore.buffers[0].after, BufferState::TransferDst);
	ASSERT_EQ(nodePlan.neuralReadAfter.buffers.size(), 1u);
	EXPECT_EQ(nodePlan.neuralReadAfter.buffers[0].buffer, &buffer);
	EXPECT_EQ(nodePlan.neuralReadAfter.buffers[0].before, BufferState::TransferDst);
	EXPECT_EQ(nodePlan.neuralReadAfter.buffers[0].after, BufferState::HostRead);
	EXPECT_TRUE(nodePlan.passBefore.buffers.empty());
	EXPECT_TRUE(nodePlan.passAfter.buffers.empty());

	auto& cmd = BeginCmd();
	EmitGraphPhaseOps(*cmd, nodePlan.neuralReadBefore);
	EmitGraphPhaseOps(*cmd, nodePlan.neuralReadAfter);
	EndSubmitWait(cmd);
	CommitGraphBarrierPlan(plan);
	EXPECT_EQ(buffer.State(), BufferState::HostRead);
	ASSERT_NE(buffer.Map(), nullptr);
}

TEST_F(GraphBarrierPlanner, NeuralReadBufferAccessIsNotPlannedInPassPhase)
{
	if (!m_hasVulkan)
		GTEST_SKIP() << "No Vulkan-capable GPU found.";

	GPUBuffer buffer = makeBuffer();
	GraphNodeAccess node;
	node.buffers.push_back(makeBufferAccess(&buffer, GraphBufferUsage::HostRead,
	                                        GraphAccessPhase::NeuralRead,
	                                        GraphAccessTiming::After));
	const std::vector<GraphNodeAccess> nodes = {node};
	const GraphBarrierPlan plan = PlanGraphBarriers(nodes);

	ASSERT_EQ(plan.nodes.size(), 1u);
	EXPECT_TRUE(plan.nodes[0].passBefore.buffers.empty());
	EXPECT_TRUE(plan.nodes[0].passAfter.buffers.empty());
	EXPECT_TRUE(plan.nodes[0].neuralReadBefore.buffers.empty());
	ASSERT_EQ(plan.nodes[0].neuralReadAfter.buffers.size(), 1u);
	EXPECT_EQ(plan.nodes[0].neuralReadAfter.buffers[0].after, BufferState::HostRead);
}

TEST_F(GraphBarrierPlanner, PredecessorsPointForwardOnly)
{
	if (!m_hasVulkan)
		GTEST_SKIP() << "No Vulkan-capable GPU found.";

	Image image = makeColorImage();

	GraphNodeAccess writer0;
	writer0.images.push_back(makeImageAccess(&image, GraphImageUsage::StorageWrite));
	GraphNodeAccess reader1;
	reader1.images.push_back(makeImageAccess(&image, GraphImageUsage::SampledRead));
	GraphNodeAccess reader2;
	reader2.images.push_back(makeImageAccess(&image, GraphImageUsage::SampledRead));
	reader2.images.push_back(makeImageAccess(&image, GraphImageUsage::SampledRead));
	GraphNodeAccess writer3;
	writer3.images.push_back(makeImageAccess(&image, GraphImageUsage::StorageWrite));

	const std::vector<GraphNodeAccess> nodes = {writer0, reader1, reader2, writer3};
	const GraphBarrierPlan plan = PlanGraphBarriers(nodes);

	ASSERT_EQ(plan.nodes.size(), 4u);

	EXPECT_TRUE(plan.nodes[0].workPredecessors.empty());
	EXPECT_TRUE(plan.nodes[0].barrierPredecessors.empty());

	for (size_t i = 0; i < plan.nodes.size(); ++i)
	{
		const GraphNodeBarrierPlan& nodePlan = plan.nodes[i];
		for (const size_t pred : nodePlan.workPredecessors)
		{
			EXPECT_LT(pred, i);
			EXPECT_NE(pred, i);
		}
		for (const size_t pred : nodePlan.barrierPredecessors)
		{
			EXPECT_LT(pred, i);
			EXPECT_NE(pred, i);
		}
		EXPECT_TRUE(std::is_sorted(nodePlan.workPredecessors.begin(),
		                           nodePlan.workPredecessors.end()));
		EXPECT_TRUE(std::is_sorted(nodePlan.barrierPredecessors.begin(),
		                           nodePlan.barrierPredecessors.end()));
		const auto workDup = std::adjacent_find(nodePlan.workPredecessors.begin(),
		                                        nodePlan.workPredecessors.end());
		EXPECT_EQ(workDup, nodePlan.workPredecessors.end());
		const auto barrierDup = std::adjacent_find(nodePlan.barrierPredecessors.begin(),
		                                           nodePlan.barrierPredecessors.end());
		EXPECT_EQ(barrierDup, nodePlan.barrierPredecessors.end());
	}

	EXPECT_EQ(plan.nodes[2].workPredecessors, (std::vector<size_t>{0}));
	EXPECT_EQ(plan.nodes[2].barrierPredecessors, (std::vector<size_t>{1}));
	EXPECT_EQ(plan.nodes[3].workPredecessors, (std::vector<size_t>{0, 1, 2}));
}
