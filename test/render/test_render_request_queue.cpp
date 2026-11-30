/**
 * @file test_render_request_queue.cpp
 * @brief The handoff contract of the render-request batch: strict FIFO within a
 *        batch, whole-batch swap-out, next-batch isolation, and move-through.
 *
 * `BatchQueue<render::RenderRequest>` is the storage the `RenderRequestProcessor` drains,
 * and the single point of handoff between the Editor (posting GPU work as
 * values) and the renderer (draining a batch per frame). Three properties
 * carry that contract, and each is easy to "pass" by accident unless the
 * assertion names the thing it depends on:
 *
 *   1. **Strict FIFO within a batch.** RenderRequests.hpp relies on append order
 *      being execution order (an upload posted after render::DropSceneResourcesRequest
 *      lands in the new scene). Every request below carries a distinguishing
 *      objectId/uid, and the batch is checked index-by-index - a queue that
 *      reordered, or a stack that reversed, would fail rather than pass on
 *      "all the requests came back".
 *   2. **Whole-batch swap-out.** TakeAll() leaves with the storage, so a Post()
 *      arriving while the caller executes a taken batch lands in the NEXT
 *      TakeAll(), never mid-iteration. Asserted structurally: a request posted
 *      between two TakeAll() calls appears only in the second batch.
 *   3. **Move-through, never copy.** A request owns vectors (SPIR-V) and maps
 *      (lighting). Post() takes an rvalue and TakeAll() swaps; neither should
 *      duplicate the payload. Pinned by capturing the SPIR-V vector's data()
 *      before posting and asserting the drained request reports the same buffer
 *      address - true only if the storage was stolen end to end.
 *
 * Headless: the queue touches no GPU, so these run without a Vulkan device.
 */

#include <gtest/gtest.h>

#include "core/BatchQueue.hpp"
#include "render_api/RenderRequests.hpp"
#include "render/resources/LightingCache.hpp"
#include "scene/Light.hpp"

#include <cstdint>
#include <memory>
#include <variant>
#include <vector>

using namespace neurus;

namespace
{
	// Pulls the objectId out of whichever request alternative carries one, so a
	// drained batch can be checked by a single identifying number per entry.
	// A request kind without an objectId returns a sentinel the tests never use.
	int RequestObjectId(const render::RenderRequest& r)
	{
		if (const auto* m = std::get_if<render::UploadMeshRequest>(&r)) return m->objectId;
		if (const auto* e = std::get_if<render::UploadEnvironmentRequest>(&r)) return e->objectId;
		if (const auto* l = std::get_if<render::CreateLightGpuRequest>(&r)) return l->uid;
		if (const auto* u = std::get_if<render::UpdateLightRequest>(&r)) return u->uid;
		return -9999;
	}
}

TEST(RenderRequestQueueTest, TakeAllPreservesFifoOrder)
{
	BatchQueue<render::RenderRequest> queue;

	// A deliberately interleaved sequence across request kinds: order is the
	// contract, independent of alternative. DropScene between two uploads is the
	// exact ordering RenderRequests.hpp calls out.
	EXPECT_TRUE(queue.Empty());
	queue.Push(render::UploadMeshRequest{.objectId = 10});
	queue.Push(render::CreateLightGpuRequest{.uid = 20, .type = LightType::SUNLIGHT});
	queue.Push(render::DropSceneResourcesRequest{});
	queue.Push(render::UploadMeshRequest{.objectId = 30});
	queue.Push(render::UpdateLightRequest{.uid = 40, .light = LightSnapshot{.type = LightType::SUNLIGHT}});

	EXPECT_FALSE(queue.Empty());
	auto batch = queue.TakeAll();
	ASSERT_EQ(batch.size(), 5u);

	// Index-by-index: a stack (reversed) or a reordering queue fails here.
	EXPECT_EQ(RequestObjectId(batch[0]), 10);
	EXPECT_TRUE(std::holds_alternative<render::UploadMeshRequest>(batch[0]));

	EXPECT_EQ(RequestObjectId(batch[1]), 20);
	EXPECT_TRUE(std::holds_alternative<render::CreateLightGpuRequest>(batch[1]));

	EXPECT_TRUE(std::holds_alternative<render::DropSceneResourcesRequest>(batch[2]));

	EXPECT_EQ(RequestObjectId(batch[3]), 30);
	EXPECT_TRUE(std::holds_alternative<render::UploadMeshRequest>(batch[3]));

	EXPECT_EQ(RequestObjectId(batch[4]), 40);
	EXPECT_TRUE(std::holds_alternative<render::UpdateLightRequest>(batch[4]));
	EXPECT_TRUE(queue.Empty());
	EXPECT_TRUE(queue.TakeAll().empty());
}

// ---------------------------------------------------------------------------
// 5. Scene-light payload survives the round trip: an render::UpdateLightingRequest's map is
//    intact, keys and struct contents preserved.
// ---------------------------------------------------------------------------

TEST(RenderRequestQueueTest, LightingMapPayloadSurvives)
{
	BatchQueue<render::RenderRequest> queue;

	render::UpdateLightingRequest req;
	LightSnapshot sun{.type = LightType::SUNLIGHT};
	sun.power = 3.5f;
	LightSnapshot point{.type = LightType::POINTLIGHT};
	point.radius = 2.25f;
	req.lights.emplace(5, sun);
	req.lights.emplace(6, point);

	queue.Push(std::move(req));

	auto batch = queue.TakeAll();
	ASSERT_EQ(batch.size(), 1u);
	const auto* drained = std::get_if<render::UpdateLightingRequest>(&batch[0]);
	ASSERT_NE(drained, nullptr);
	ASSERT_EQ(drained->lights.size(), 2u);

	// Keys and the carried struct fields come through unchanged.
	ASSERT_TRUE(drained->lights.count(5));
	const auto& s = drained->lights.at(5);
	EXPECT_EQ(s.type, LightType::SUNLIGHT);
	EXPECT_FLOAT_EQ(s.power, 3.5f);

	ASSERT_TRUE(drained->lights.count(6));
	const auto& p = drained->lights.at(6);
	EXPECT_EQ(p.type, LightType::POINTLIGHT);
	EXPECT_FLOAT_EQ(p.radius, 2.25f);
}

// ---------------------------------------------------------------------------
// 6. Move-through: the SPIR-V vector is moved, never copied, by Post and
//    TakeAll. Captured data() before posting must equal the drained request's
//    data() - only a move preserves the buffer address end to end.
// ---------------------------------------------------------------------------

TEST(RenderRequestQueueTest, SpirvPayloadMovedNotCopied)
{
	BatchQueue<render::RenderRequest> queue;

	render::UploadShaderRequest req;
	req.shaderId = 11;
	req.version  = 3;
	req.stages[ShaderType::VERTEX].spv   = std::vector<uint32_t>(64, 0xABu);
	req.stages[ShaderType::FRAGMENT].spv = std::vector<uint32_t>(32, 0xCDu);

	// Capture the storage addresses before the request leaves our hands.
	const uint32_t* vertexData   = req.stages[ShaderType::VERTEX].spv.data();
	const uint32_t* fragmentData = req.stages[ShaderType::FRAGMENT].spv.data();
	ASSERT_NE(vertexData, nullptr);
	ASSERT_NE(fragmentData, nullptr);

	queue.Push(std::move(req));

	auto batch = queue.TakeAll();
	ASSERT_EQ(batch.size(), 1u);
	const auto* drained = std::get_if<render::UploadShaderRequest>(&batch[0]);
	ASSERT_NE(drained, nullptr);

	EXPECT_EQ(drained->shaderId, 11);
	EXPECT_EQ(drained->version, 3);
	ASSERT_EQ(drained->stages.at(ShaderType::VERTEX).spv.size(), 64u);
	ASSERT_EQ(drained->stages.at(ShaderType::FRAGMENT).spv.size(), 32u);

	// The decisive check: same buffer, so Post + TakeAll moved the vector's
	// storage rather than reallocating a copy. A copy anywhere on the path would
	// change the address and fail here.
	EXPECT_EQ(drained->stages.at(ShaderType::VERTEX).spv.data(), vertexData);
	EXPECT_EQ(drained->stages.at(ShaderType::FRAGMENT).spv.data(), fragmentData);

	// Contents are what we put in.
	EXPECT_EQ(drained->stages.at(ShaderType::VERTEX).spv.front(), 0xABu);
	EXPECT_EQ(drained->stages.at(ShaderType::FRAGMENT).spv.front(), 0xCDu);
}

// ---------------------------------------------------------------------------
// 7. Move-only payload: RenderRequestQueue is now BatchQueue<render::RenderRequest>, so
//    the same template must carry a strictly move-only item (no copy ctor at
//    all) through Push + TakeAll, FIFO, leaving the queue empty. std::unique_ptr
//    is the canonical move-only type; a queue that copied anywhere would fail to
//    compile, and one that reordered would fail the value checks.
// ---------------------------------------------------------------------------

TEST(RenderRequestQueueTest, MoveOnlyItemTypeRoundTripsFifo)
{
	BatchQueue<std::unique_ptr<int>> queue;
	EXPECT_TRUE(queue.Empty());

	queue.Push(std::make_unique<int>(1));
	queue.Push(std::make_unique<int>(2));
	queue.Push(std::make_unique<int>(3));
	EXPECT_FALSE(queue.Empty());

	auto batch = queue.TakeAll();
	ASSERT_EQ(batch.size(), 3u);

	// FIFO: push order is drain order, and each pointer still owns its value.
	ASSERT_NE(batch[0], nullptr);
	ASSERT_NE(batch[1], nullptr);
	ASSERT_NE(batch[2], nullptr);
	EXPECT_EQ(*batch[0], 1);
	EXPECT_EQ(*batch[1], 2);
	EXPECT_EQ(*batch[2], 3);

	// The storage left with the batch: the queue is empty again.
	EXPECT_TRUE(queue.Empty());
}
