/**
 * @file test_graph_access.cpp
 * @brief Graph access usage to state/read-write mappings.
 */

#include <gtest/gtest.h>

#include "render/render_graph/GraphAccess.hpp"

using namespace neurus;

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
	EXPECT_TRUE(GraphBufferUsageReads(GraphBufferUsage::ShaderRead));
	EXPECT_FALSE(GraphBufferUsageWrites(GraphBufferUsage::ShaderRead));
	EXPECT_FALSE(GraphBufferUsageReads(GraphBufferUsage::HostWrite));
}
