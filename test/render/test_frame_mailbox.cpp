/**
 * @file test_frame_mailbox.cpp
 * @brief The handoff contract of FrameMailbox: latest-wins, never a stall, and
 *        a wake path that interrupts the wait for control messages.
 *
 * The mailbox exists for one reason first: the Qt main thread must be able to
 * publish a frame while the render thread is still busy with the previous one,
 * and it must cost the main thread nothing to do so. Two properties carry that,
 * and both are easy to "pass" by accident:
 *
 *   1. **Latest-wins.** A publish into an unconsumed slot REPLACES what was
 *      there. So every snapshot published below carries a distinguishing
 *      `activeObjectId`, and each assertion names the id it expects. A queue
 *      would hand back the oldest frame and fail; a test that only checked
 *      "some snapshot came back" would pass for a queue, which is the exact
 *      bug this type is meant to make impossible.
 *   2. **The producer never blocks.** Asserted structurally, never by timing:
 *      the publish-side tests run with no consumer in existence at all, so a
 *      `Publish` that waited for a reader would never reach the next line. No
 *      `sleep_for` guesses anywhere - the thread tests rendezvous on a
 *      condition variable and every cross-thread wait is bounded, so a missing
 *      `notify` fails the test instead of hanging the suite.
 *
 * The `requests` field carries the other half of the handoff, and it follows the
 * opposite rule: a request is a command, so it is never dropped. A Publish that
 * displaces a pending frame, and an Invalidate that drops one, keep that frame's
 * requests and put them in front of the next published frame's own. Those rules,
 * and Idle taking a frame that carries requests, are pinned in the last section
 * below.
 *
 * The render thread also blocks here and nowhere else, so Acquire() must be
 * interruptible: a Wake() posted while no frame is coming has to break the wait
 * and return Interrupted, outranking a pending frame but not a stop. Those three
 * outcomes (Frame, Interrupted, Stopped) and their priority are pinned below,
 * including the coalescing of repeated Wake() into a single Interrupted and the
 * enqueue-then-Wake ordering the owner relies on.
 *
 * Two more behaviours follow from the renderer being allowed to stop drawing:
 * AcquireMode lets a consumer that is still accumulating redraw the frame it
 * already holds (Reuse, which never blocks) or park on control messages alone
 * (Idle, which ignores publishes), and Invalidate() guarantees that a frame
 * published before a request is never drawn after it. Both are pinned below,
 * including the rule that they fall back to Wait until a frame has actually been
 * delivered.
 *
 * `Publish` must also MOVE: a frame owns a snapshot of two vectors and two draw
 * lists plus the request list, so a copy per frame is a per-frame allocation on
 * the UI thread. That is pinned by capturing `meshes.data()` before publishing
 * and asserting the acquired snapshot reports the same buffer address - true
 * only if the vector's storage was stolen rather than duplicated.
 *
 * Threading is standard C++ only (std::thread + mutex + condition_variable and
 * std::promise/std::future), matching ThreadPool: AppleClang's libc++ ships no
 * <stop_token>, so there is no std::jthread here.
 */

#include <gtest/gtest.h>

#include "render/FrameMailbox.hpp"
#include "render/PublishedFrame.hpp"
#include "render_api/RenderRequests.hpp"

#include <chrono>
#include <condition_variable>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

using namespace neurus;

namespace
{

/// @brief Upper bound on every cross-thread wait - generous, never a timing assumption.
constexpr auto WAIT_LIMIT = std::chrono::seconds(5);

/**
 * @brief A snapshot tagged so it can be told apart from every other snapshot.
 * @param id          Written to activeObjectId and folded into each mesh's UID.
 * @param meshCount   Mesh entries to allocate; >= 1 guarantees a non-null data().
 */
RenderFrameSnapshot MakeSnapshot(int id, size_t meshCount = 2)
{
	RenderFrameSnapshot snapshot;
	snapshot.hasScene       = true;
	snapshot.activeObjectId = id;
	snapshot.meshes.reserve(meshCount);
	for (size_t i = 0; i < meshCount; ++i)
	{
		MeshInstanceSnapshot mesh;
		mesh.objectId = id * 1000 + static_cast<int>(i);
		snapshot.meshes.push_back(mesh);
	}
	return snapshot;
}

/**
 * @brief A publishable frame: the tagged snapshot plus the requests it carries.
 * @param id          Snapshot tag; see MakeSnapshot.
 * @param meshCount   Mesh entries in the snapshot.
 * @param requests    Requests the publishing tick posted, in posting order.
 */
PublishedFrame MakeFrame(int id, size_t meshCount = 2, std::vector<render::RenderRequest> requests = {})
{
	PublishedFrame frame;
	frame.snapshot = MakeSnapshot(id, meshCount);
	frame.requests = std::move(requests);
	return frame;
}

/**
 * @brief The uids of the render::CreateLightGpuRequest values in a frame, in order.
 *
 * Requests carry no printable identity of their own, so the tests tag each one
 * with a uid and read the sequence back - the only way to pin "these requests,
 * in this order" rather than "some requests".
 */
std::vector<int> RequestUids(const PublishedFrame& frame)
{
	std::vector<int> uids;
	for (const render::RenderRequest& request : frame.requests)
	{
		if (const auto* light = std::get_if<render::CreateLightGpuRequest>(&request))
			uids.push_back(light->uid);
	}
	return uids;
}

/**
 * @brief A render::CreateLightGpuRequest carrying @p uid, which the tests read back.
 *
 * Requests have no printable identity, so the uid is the witness for "this
 * request, in this position" in the sequence assertions below.
 */
render::RenderRequest LightRequest(int uid)
{
	render::CreateLightGpuRequest request;
	request.uid = uid;
	return request;
}

/// @brief A frame carrying one render::CreateLightGpuRequest tagged @p uid.
PublishedFrame MakeRequestFrame(int id, int uid)
{
	return MakeFrame(id, 2, {LightRequest(uid)});
}

/**
 * @brief Shared state for the two-thread tests, plus the mailbox under test.
 *
 * Held through a shared_ptr and captured by value by the consumer thread: a
 * consumer that never wakes can then be detached and reported as a failure
 * without dangling references into the test's stack.
 */
struct Handoff
{
	FrameMailbox mailbox;

	std::mutex              mutex;
	std::condition_variable cv;

	bool parked   = false;  ///< Consumer is about to enter Acquire().
	bool finished = false;  ///< Consumer returned from that Acquire().

	AcquireStatus               status       = AcquireStatus::Frame;  ///< What that Acquire() returned.
	int                         acquiredId   = 0;        ///< activeObjectId it saw, on Frame.
	const MeshInstanceSnapshot* acquiredData = nullptr;  ///< Its meshes buffer address, on Frame.
	std::vector<int>            acquiredRequests;        ///< Uids of its CreateLightGpuRequests, on Frame.

	/// Set before the consumer starts: which mode that single Acquire() asks for.
	AcquireMode mode = AcquireMode::Wait;

	/**
	 * @brief Clear the per-Acquire record so one handoff can serve several phases.
	 *
	 * The mailbox is deliberately KEPT: a later phase must run against the very
	 * mailbox the earlier phase seeded and invalidated - a fresh one would have
	 * its own needFresh state and no slot, which is how a test can pass without
	 * observing the behaviour it claims to pin. Call only with no consumer
	 * running: the fields are otherwise only written under `mutex`.
	 */
	void Reset()
	{
		std::lock_guard<std::mutex> lock(mutex);
		parked       = false;
		finished     = false;
		status       = AcquireStatus::Frame;
		acquiredId   = 0;
		acquiredData = nullptr;
		acquiredRequests.clear();
	}
};

/** @brief Wait for a predicate on the handoff, bounded. @return False on timeout. */
template <typename Pred>
bool WaitUntil(Handoff& handoff, Pred pred)
{
	std::unique_lock<std::mutex> lock(handoff.mutex);
	return handoff.cv.wait_for(lock, WAIT_LIMIT, pred);
}

/**
 * @brief Consumer body: announce, block in Acquire() once, record what came back.
 *
 * Takes the handoff by value so the thread keeps it alive on its own. The mode
 * is read from the handoff, so one body serves Wait, Reuse and Idle.
 */
void ConsumeOneFrame(std::shared_ptr<Handoff> handoff)
{
	{
		std::lock_guard<std::mutex> lock(handoff->mutex);
		handoff->parked = true;
	}
	handoff->cv.notify_all();

	PublishedFrame frame;
	const AcquireStatus status = handoff->mailbox.Acquire(frame, handoff->mode);

	{
		std::lock_guard<std::mutex> lock(handoff->mutex);
		handoff->status       = status;
		handoff->acquiredId   = (status == AcquireStatus::Frame) ? frame.snapshot.activeObjectId : 0;
		handoff->acquiredData = (status == AcquireStatus::Frame && !frame.snapshot.meshes.empty())
		                            ? frame.snapshot.meshes.data()
		                            : nullptr;
		if (status == AcquireStatus::Frame)
			handoff->acquiredRequests = RequestUids(frame);
		handoff->finished = true;
	}
	handoff->cv.notify_all();
}

/**
 * @brief Nudge the scheduler so an announced consumer reaches its wait.
 *
 * Yields rather than sleeps: no duration is being assumed correct. The tests
 * that use this also repeat, so the parked case is exercised many times over.
 */
void LetConsumerReachTheWait()
{
	for (int spin = 0; spin < 128; ++spin)
		std::this_thread::yield();
}

/// @brief How long a "still blocked" probe waits before it concludes nothing happened.
constexpr auto BLOCKED_PROBE_LIMIT = std::chrono::milliseconds(100);

/**
 * @brief Bounded check that the consumer has NOT returned yet.
 *
 * A state with no event to wait on is only observable by waiting a little; the
 * flake direction is safe, since a scheduling hiccup can only make this return
 * true when the consumer really did finish. True means "it finished", i.e. a
 * failure for every caller below.
 */
bool FinishedWithin(Handoff& handoff, std::chrono::milliseconds limit)
{
	std::unique_lock<std::mutex> lock(handoff.mutex);
	return handoff.cv.wait_for(lock, limit, [&] { return handoff.finished; });
}

/**
 * @brief Start a consumer on @p handoff and wait (bounded) until it is parked.
 * @param consumer  Receives the new thread; joined by the caller on success.
 * @return False when the consumer never announced itself. The thread may then
 *         still be about to enter Acquire(), so it is detached after a
 *         RequestStop() - a detached thread parked forever on a destroyed
 *         mailbox is far worse than a failure. The handoff is a shared_ptr the
 *         consumer co-owns, so a detached consumer never dangles.
 */
bool StartAndPark(std::thread& consumer, const std::shared_ptr<Handoff>& handoff)
{
	consumer = std::thread(ConsumeOneFrame, handoff);
	if (WaitUntil(*handoff, [&] { return handoff->parked; }))
	{
		LetConsumerReachTheWait();
		return true;
	}

	handoff->mailbox.RequestStop();
	consumer.detach();
	return false;
}

} // namespace

// ============================================================================
// Latest-wins: an unconsumed frame is replaced, not queued
// ============================================================================

TEST(FrameMailboxTest, Acquire_EmptiesTheSlotSoAReplacedFrameIsGoneNotShadowed)
{
	auto handoff = std::make_shared<Handoff>();
	handoff->mailbox.Publish(MakeFrame(1));
	handoff->mailbox.Publish(MakeFrame(2));
	handoff->mailbox.Publish(MakeFrame(3, 2));

	PublishedFrame newest;
	ASSERT_EQ(handoff->mailbox.Acquire(newest), AcquireStatus::Frame);
	EXPECT_EQ(newest.snapshot.activeObjectId, 3) << "the drain must return the newest frame";

	ASSERT_EQ(newest.snapshot.meshes.size(), 2u);
	EXPECT_EQ(newest.snapshot.meshes.front().objectId, 3000);

	std::thread consumer(ConsumeOneFrame, handoff);
	ASSERT_TRUE(WaitUntil(*handoff, [&] { return handoff->parked; }))
		<< "consumer never announced itself";
	LetConsumerReachTheWait();

	// With no further Publish the consumer must still be inside Acquire(). Had 1
	// or 2 survived under 3, this Acquire would have returned one of them.
	constexpr auto BLOCKED_PROBE = std::chrono::milliseconds(100);
	bool           finishedEarly = false;
	{
		std::unique_lock<std::mutex> lock(handoff->mutex);
		finishedEarly = handoff->cv.wait_for(lock, BLOCKED_PROBE, [&] { return handoff->finished; });
	}
	EXPECT_FALSE(finishedEarly)
		<< "the slot was not empty after the drain: a replaced frame was still deliverable";

	handoff->mailbox.RequestStop();
	ASSERT_TRUE(WaitUntil(*handoff, [&] { return handoff->finished; }))
		<< "RequestStop must wake the parked consumer";
	consumer.join();
	EXPECT_EQ(handoff->status, AcquireStatus::Stopped)
		<< "the consumer must have been woken by stop, not by a leftover frame";
}

// ============================================================================
// The producer never blocks
// ============================================================================

TEST(FrameMailboxTest, Publish_NeverBlocksWithNoConsumerInExistence)
{
	// No consumer thread is ever created to drain this mailbox. Every Publish
	// lands in a slot that is already full from the second one onwards, so a
	// mailbox that waited for a reader - a bounded queue, a rendezvous handoff,
	// anything back-pressured - would never return from the loop below, and the
	// assertions after it would never run. Reaching them *is* the assertion.
	//
	// The loop runs on its own thread with a bounded wait on a "done" flag
	// rather than inline, because gtest_discover_tests sets no per-test TIMEOUT:
	// a regression that blocked Publish would otherwise sit for ctest's 1500 s
	// global default - 25 minutes - before anyone saw a diagnostic. On timeout
	// the publisher is detached (it is wedged inside Publish and can never be
	// joined) and the test fails at once. The mailbox is a shared_ptr the thread
	// co-owns, and a wedged publisher only ever touches that mailbox, so a
	// detached publisher never dangles into freed storage.
	auto mailbox = std::make_shared<FrameMailbox>();

	std::mutex              mutex;
	std::condition_variable cv;
	bool                    done      = false;
	int                     published = 0;

	constexpr int PUBLISH_COUNT = 256;
	std::thread   publisher([mailbox, &mutex, &cv, &done, &published]
	{
		for (int id = 1; id <= PUBLISH_COUNT; ++id)
		{
			mailbox->Publish(MakeFrame(id));
			++published;
		}
		{
			std::lock_guard<std::mutex> lock(mutex);
			done = true;
		}
		cv.notify_all();
	});

	bool finished = false;
	{
		std::unique_lock<std::mutex> lock(mutex);
		finished = cv.wait_for(lock, WAIT_LIMIT, [&] { return done; });
	}
	if (!finished)
	{
		publisher.detach();
		FAIL() << "Publish blocked with no consumer draining the slot";
	}
	publisher.join();

	EXPECT_EQ(published, PUBLISH_COUNT) << "every Publish must have returned without a reader";
	EXPECT_FALSE(mailbox->StopRequested()) << "publishing must not imply stop";

	PublishedFrame frame;
	ASSERT_EQ(mailbox->Acquire(frame), AcquireStatus::Frame);
	EXPECT_EQ(frame.snapshot.activeObjectId, PUBLISH_COUNT) << "only the last of the 256 frames survives";
}

// ============================================================================
// Publish moves - it must not copy the frame
// ============================================================================

TEST(FrameMailboxTest, PublishMovesPayloadBuffersOnInsertionAndReplacement)
{
	for (const bool replacePending : {false, true})
	{
		SCOPED_TRACE(replacePending);
		FrameMailbox mailbox;
		if (replacePending)
			mailbox.Publish(MakeFrame(30, 3));
		PublishedFrame frame = MakeFrame(21, 4);
		frame.snapshot.lights.push_back(LightSnapshot{});
		frame.snapshot.debugDraw.segments.push_back(DebugSegment{});
		frame.snapshot.gizmoDraw.segments.push_back(OverlaySegment{});
		render::CreateLightGpuRequest request;
		request.uid = 7;
		frame.requests.push_back(request);

		const MeshInstanceSnapshot* meshes    = frame.snapshot.meshes.data();
		const LightSnapshot*        lights    = frame.snapshot.lights.data();
		const DebugSegment*         debugSegs = frame.snapshot.debugDraw.segments.data();
		const OverlaySegment*       gizmoSegs = frame.snapshot.gizmoDraw.segments.data();
		const render::RenderRequest*        requests  = frame.requests.data();
		ASSERT_NE(meshes, nullptr);
		ASSERT_NE(lights, nullptr);
		ASSERT_NE(debugSegs, nullptr);
		ASSERT_NE(gizmoSegs, nullptr);
		ASSERT_NE(requests, nullptr);

		mailbox.Publish(std::move(frame));

		PublishedFrame acquired;
		ASSERT_EQ(mailbox.Acquire(acquired), AcquireStatus::Frame);
		EXPECT_EQ(acquired.snapshot.activeObjectId, 21);
		EXPECT_EQ(acquired.snapshot.meshes.data(), meshes) << "mesh storage was copied, not moved";
		EXPECT_EQ(acquired.snapshot.lights.data(), lights) << "light storage was copied, not moved";
		EXPECT_EQ(acquired.snapshot.debugDraw.segments.data(), debugSegs)
			<< "debug segment storage was copied, not moved";
		EXPECT_EQ(acquired.snapshot.gizmoDraw.segments.data(), gizmoSegs)
			<< "gizmo segment storage was copied, not moved";
		EXPECT_EQ(acquired.requests.data(), requests) << "request storage was copied, not moved";
		EXPECT_EQ(RequestUids(acquired), std::vector<int>{7}) << "the request itself must survive too";
	}
}

// ============================================================================
// Stop - orderings and priority
// ============================================================================

TEST(FrameMailboxTest, StopIsStickyAndTakesPrecedenceInEveryMode)
{
	FrameMailbox mailbox;
	EXPECT_FALSE(mailbox.StopRequested());
	mailbox.Publish(MakeFrame(1));
	mailbox.Invalidate();
	mailbox.Wake();
	mailbox.Publish(MakeFrame(2));
	mailbox.RequestStop();
	EXPECT_TRUE(mailbox.StopRequested());

	for (const auto mode : {AcquireMode::Wait, AcquireMode::Reuse, AcquireMode::Idle})
	{
		SCOPED_TRACE(static_cast<int>(mode));
		PublishedFrame out = MakeFrame(-1);
		EXPECT_EQ(mailbox.Acquire(out, mode), AcquireStatus::Stopped);
		EXPECT_EQ(out.snapshot.activeObjectId, -1);
		mailbox.RequestStop();
		mailbox.Wake();
		EXPECT_EQ(mailbox.Acquire(out, mode), AcquireStatus::Stopped);
	}
}

// ============================================================================
// Wake - interrupt the wait for a control message
// ============================================================================

TEST(FrameMailboxTest, CoalescedWakesInterruptOnceAndPreserveThePendingFrame)
{
	FrameMailbox mailbox;
	mailbox.Wake();
	mailbox.Wake();
	mailbox.Publish(MakeFrame(50));

	PublishedFrame out = MakeFrame(99, 3);
	const auto* meshes = out.snapshot.meshes.data();
	EXPECT_EQ(mailbox.Acquire(out), AcquireStatus::Interrupted);
	EXPECT_EQ(out.snapshot.activeObjectId, 99);
	EXPECT_EQ(out.snapshot.meshes.data(), meshes);
	ASSERT_EQ(mailbox.Acquire(out), AcquireStatus::Frame);
	EXPECT_EQ(out.snapshot.activeObjectId, 50);
}

// ============================================================================
// Stop, Publish and Wake must each wake a consumer already blocked
// ============================================================================

TEST(FrameMailboxTest, RequestStop_WakesAnAcquireThatIsAlreadyBlocked)
{
	// A consumer parks inside Acquire() on an empty mailbox, and only then does
	// the main thread stop it. Without the notify in RequestStop the consumer
	// stays parked forever, so the wait is bounded and the thread is detached
	// on timeout - the test fails loudly instead of wedging the suite. Repeated
	// so the parked case is hit over and over rather than once by luck.
	for (int iter = 0; iter < 32; ++iter)
	{
		auto        handoff = std::make_shared<Handoff>();
		std::thread consumer(ConsumeOneFrame, handoff);

		if (!WaitUntil(*handoff, [&] { return handoff->parked; }))
		{
			// Stop first: a consumer that has not announced itself yet may still
			// reach Acquire(), and a detached thread parked there never leaves.
			handoff->mailbox.RequestStop();
			consumer.detach();
			FAIL() << "consumer never announced itself (iter " << iter << ")";
		}
		LetConsumerReachTheWait();

		handoff->mailbox.RequestStop();
		if (!WaitUntil(*handoff, [&] { return handoff->finished; }))
		{
			consumer.detach();
			FAIL() << "RequestStop did not wake the blocked Acquire (iter " << iter << ")";
		}
		consumer.join();

		EXPECT_EQ(handoff->status, AcquireStatus::Stopped)
			<< "a woken-by-stop Acquire must return Stopped (iter " << iter << ")";
		EXPECT_EQ(handoff->acquiredId, 0) << "no frame was ever published (iter " << iter << ")";
	}
}

TEST(FrameMailboxTest, Publish_WakesAnAcquireThatIsAlreadyBlockedAndHandsOverThatFrame)
{
	// The normal path, same shape: the consumer is waiting first, so delivery
	// depends on Publish's notify. The buffer address check rides along to show
	// the frame crossed the thread boundary by move, not by copy.
	for (int iter = 0; iter < 32; ++iter)
	{
		auto        handoff = std::make_shared<Handoff>();
		std::thread consumer(ConsumeOneFrame, handoff);

		if (!WaitUntil(*handoff, [&] { return handoff->parked; }))
		{
			// Stop first: a consumer that has not announced itself yet may still
			// reach Acquire(), and a detached thread parked there never leaves.
			handoff->mailbox.RequestStop();
			consumer.detach();
			FAIL() << "consumer never announced itself (iter " << iter << ")";
		}
		LetConsumerReachTheWait();

		PublishedFrame              frame  = MakeFrame(77, 3);
		const MeshInstanceSnapshot* meshes = frame.snapshot.meshes.data();
		handoff->mailbox.Publish(std::move(frame));

		if (!WaitUntil(*handoff, [&] { return handoff->finished; }))
		{
			handoff->mailbox.RequestStop();
			consumer.detach();
			FAIL() << "Publish did not wake the blocked Acquire (iter " << iter << ")";
		}
		consumer.join();

		EXPECT_EQ(handoff->status, AcquireStatus::Frame)
			<< "the consumer must have received a frame (iter " << iter << ")";
		EXPECT_EQ(handoff->acquiredId, 77) << "wrong frame delivered (iter " << iter << ")";
		EXPECT_EQ(handoff->acquiredData, meshes) << "frame was copied across the thread (iter " << iter << ")";
	}
}

TEST(FrameMailboxTest, Wake_WakesAConsumerBlockedInAcquireOnAnotherThread)
{
	// The wake path's cross-thread guarantee: a consumer parked inside Acquire()
	// on an empty mailbox must return Interrupted when another thread calls
	// Wake(). A std::promise/future carries the status back and bounds the wait
	// at WAIT_LIMIT; on timeout the test adds a failure, requests stop to free
	// the parked consumer, and joins - so a regression fails instead of hanging
	// ctest, and the thread is joined on every path.
	FrameMailbox mailbox;

	std::promise<AcquireStatus> result;
	std::future<AcquireStatus>  future = result.get_future();

	std::thread consumer([&]
	{
		PublishedFrame frame;
		result.set_value(mailbox.Acquire(frame));
	});

	// Wake is set under the mailbox mutex, so even if it races the consumer
	// about to park it cannot be lost: whichever wins, the wait predicate sees
	// the flag. No parked handshake is needed for correctness.
	LetConsumerReachTheWait();
	mailbox.Wake();

	const bool woke = (future.wait_for(WAIT_LIMIT) == std::future_status::ready);
	if (!woke)
	{
		ADD_FAILURE() << "Wake did not wake the blocked Acquire within the time limit";
		mailbox.RequestStop();  // free the parked consumer so it can be joined
	}
	consumer.join();

	// After join the consumer has set the promise on every path.
	const AcquireStatus status = future.get();
	if (woke)
		EXPECT_EQ(status, AcquireStatus::Interrupted) << "a consumer woken by Wake must return Interrupted";
}

TEST(FrameMailboxTest, EnqueueThenWake_IsSeenByTheConsumerDrainingOnInterrupted)
{
	// The owner's ordering contract: enqueue the control message FIRST, then
	// Wake(). This proves that ordering is sufficient - the consumer, on
	// Interrupted, finds the message already in its queue. The consumer pushes
	// the value it drained into a promise; the main thread requires it saw the
	// enqueued value. Bounded wait, stop-and-join on timeout, join on every path.
	FrameMailbox mailbox;

	std::mutex       controlMutex;
	std::vector<int> controlQueue;

	std::promise<int> drained;
	std::future<int>  future = drained.get_future();

	std::thread consumer([&]
	{
		for (;;)
		{
			PublishedFrame frame;
			const AcquireStatus s = mailbox.Acquire(frame);
			if (s == AcquireStatus::Stopped)
			{
				drained.set_value(-1);  // woken by stop before any message was seen
				return;
			}
			if (s == AcquireStatus::Interrupted)
			{
				std::lock_guard<std::mutex> lock(controlMutex);
				if (!controlQueue.empty())
				{
					drained.set_value(controlQueue.front());
					return;
				}
			}
			// On Frame, or an Interrupted that found nothing, loop and wait again.
		}
	});

	{
		std::lock_guard<std::mutex> lock(controlMutex);
		controlQueue.push_back(1234);
	}
	mailbox.Wake();

	const bool ready = (future.wait_for(WAIT_LIMIT) == std::future_status::ready);
	if (!ready)
	{
		ADD_FAILURE() << "the consumer never drained the control message after enqueue-then-Wake";
		mailbox.RequestStop();  // free the parked consumer so it can be joined
	}
	consumer.join();

	const int seen = future.get();
	if (ready)
		EXPECT_EQ(seen, 1234) << "enqueue-then-Wake must make the message visible on Interrupted";
}

// ============================================================================
// Under real concurrency: never an older frame than one already consumed
// ============================================================================

TEST(FrameMailboxTest, Acquire_NeverYieldsAFrameOlderThanOneAlreadyConsumed)
{
	// A producer running flat out against a real consumer thread. Ids increase
	// monotonically as they are published, so the sequence the consumer observes
	// must be strictly increasing. What that proves is narrower than latest-wins:
	// a plain FIFO queue fed 1..500 and drained in order would also come back
	// strictly increasing - and would satisfy received.size() <= 500 too - so
	// this test does NOT discriminate a queue from a slot. Latest-wins lives in
	// the Publish_Replaces* / Acquire_Empties* tests above. What this one does
	// catch is no duplicate delivery, no out-of-order delivery, no torn or
	// garbage id, and no deadlock under genuine contention - and it hands a
	// future TSan run a clean, racy workload to inspect. How many frames get
	// dropped is scheduling-dependent and is deliberately not asserted.
	auto mailbox = std::make_shared<FrameMailbox>();

	std::mutex              mutex;
	std::condition_variable cv;
	std::vector<int>        received;

	std::thread consumer([&]
	{
		for (;;)
		{
			PublishedFrame frame;
			const AcquireStatus s = mailbox->Acquire(frame);
			if (s == AcquireStatus::Stopped)
				break;
			if (s == AcquireStatus::Interrupted)
				continue;
			{
				std::lock_guard<std::mutex> lock(mutex);
				received.push_back(frame.snapshot.activeObjectId);
			}
			cv.notify_all();
		}
	});

	// Hand over one frame and wait for it, so the run below cannot finish
	// before the consumer has started and leave nothing to check.
	constexpr int PUBLISH_COUNT = 500;
	mailbox->Publish(MakeFrame(1));
	bool started = false;
	{
		std::unique_lock<std::mutex> lock(mutex);
		started = cv.wait_for(lock, WAIT_LIMIT, [&] { return !received.empty(); });
	}
	if (!started)
	{
		mailbox->RequestStop();
		consumer.join();
		FAIL() << "consumer never received the first frame";
	}

	for (int id = 2; id <= PUBLISH_COUNT; ++id)
		mailbox->Publish(MakeFrame(id));

	mailbox->RequestStop();
	consumer.join();

	std::lock_guard<std::mutex> lock(mutex);
	ASSERT_FALSE(received.empty());
	EXPECT_EQ(received.front(), 1) << "the first frame published is the first one consumed";
	EXPECT_LE(received.size(), static_cast<size_t>(PUBLISH_COUNT));
	for (size_t i = 1; i < received.size(); ++i)
		EXPECT_GT(received[i], received[i - 1])
			<< "frame " << received[i] << " arrived after " << received[i - 1];
	for (int id : received)
		EXPECT_TRUE(id >= 1 && id <= PUBLISH_COUNT) << "unknown frame id " << id;
}

// ============================================================================
// Reuse: redraw the frame already held instead of waiting for a new one
// ============================================================================

TEST(FrameMailboxTest, ReuseTakesPendingFramesAndOtherwiseRepeatsWithoutTouchingOutput)
{
	FrameMailbox mailbox;

	mailbox.Publish(MakeFrame(1));
	PublishedFrame held;
	ASSERT_EQ(mailbox.Acquire(held, AcquireMode::Reuse), AcquireStatus::Frame)
		<< "the first Reuse has no frame to repeat, so it must wait for one";
	EXPECT_EQ(held.snapshot.activeObjectId, 1);

	PublishedFrame              probe  = MakeFrame(-1, 3);
	const MeshInstanceSnapshot* before = probe.snapshot.meshes.data();
	EXPECT_EQ(mailbox.Acquire(probe, AcquireMode::Reuse), AcquireStatus::Repeat)
		<< "an empty slot must yield Repeat, not a block and not a stale frame";
	EXPECT_EQ(probe.snapshot.activeObjectId, -1) << "out must be untouched on Repeat";
	EXPECT_EQ(probe.snapshot.meshes.data(), before) << "out storage must be untouched on Repeat";

	mailbox.Publish(MakeFrame(3));
	ASSERT_EQ(mailbox.Acquire(probe, AcquireMode::Reuse), AcquireStatus::Frame);
	EXPECT_EQ(probe.snapshot.activeObjectId, 3);
}

TEST(FrameMailboxTest, Acquire_ReuseAndIdleWaitForTheVeryFirstFrame)
{
	// needFresh starts true because the consumer holds no frame yet: Reuse would
	// have nothing to redraw and Idle nothing to keep showing. Both must behave
	// exactly like Wait until the first Publish arrives.
	for (AcquireMode mode : {AcquireMode::Reuse, AcquireMode::Idle})
	{
		auto handoff = std::make_shared<Handoff>();
		handoff->mode = mode;

		std::thread consumer;
		ASSERT_TRUE(StartAndPark(consumer, handoff))
			<< "consumer never announced itself (mode " << static_cast<int>(mode) << ")";
		EXPECT_FALSE(FinishedWithin(*handoff, BLOCKED_PROBE_LIMIT))
			<< "mode " << static_cast<int>(mode) << " returned before any frame existed";

		handoff->mailbox.Publish(MakeFrame(4));
		ASSERT_TRUE(WaitUntil(*handoff, [&] { return handoff->finished; }))
			<< "the first Publish did not release mode " << static_cast<int>(mode);
		consumer.join();

		EXPECT_EQ(handoff->status, AcquireStatus::Frame)
			<< "the first frame must be delivered, not repeated";
		EXPECT_EQ(handoff->acquiredId, 4);
	}
}

// ============================================================================
// Idle: park until a control message, and leave published frames alone
// ============================================================================

TEST(FrameMailboxTest, Acquire_IdleIgnoresAPublishAndYieldsToAWake)
{
	// A renderer that has converged has nothing to do with a new frame, so an
	// Idle consumer must not be woken out of its wait by one - and must leave
	// the frame in the slot for whoever asks next. The blocked probe is the only
	// way to observe "still waiting"; a scheduling hiccup can only make it pass,
	// never fail.
	auto handoff  = std::make_shared<Handoff>();
	handoff->mode = AcquireMode::Idle;

	// Seed the mailbox the consumer actually uses: until it has delivered a
	// frame, needFresh makes Idle behave like Wait.
	handoff->mailbox.Publish(MakeFrame(1));
	PublishedFrame first;
	ASSERT_EQ(handoff->mailbox.Acquire(first), AcquireStatus::Frame) << "seed the held-frame state";

	std::thread consumer;
	ASSERT_TRUE(StartAndPark(consumer, handoff)) << "consumer never announced itself";

	handoff->mailbox.Publish(MakeFrame(2));
	EXPECT_FALSE(FinishedWithin(*handoff, BLOCKED_PROBE_LIMIT))
		<< "a Publish must not end an Idle wait";

	handoff->mailbox.Wake();
	ASSERT_TRUE(WaitUntil(*handoff, [&] { return handoff->finished; }))
		<< "Wake must return an Idle consumer";
	consumer.join();

	EXPECT_EQ(handoff->status, AcquireStatus::Interrupted) << "an Idle wait ends on Wake, not on a frame";
	EXPECT_EQ(handoff->acquiredId, 0) << "Idle must never take a frame";

	PublishedFrame kept;
	ASSERT_EQ(handoff->mailbox.Acquire(kept), AcquireStatus::Frame)
		<< "the published frame must still be in the slot for the next Wait";
	EXPECT_EQ(kept.snapshot.activeObjectId, 2) << "Idle consumed the frame it was not going to draw";
}

TEST(FrameMailboxTest, Acquire_IdleReturnsStoppedWhenStopIsRequested)
{
	// An Idle consumer is the most deeply parked one there is - it ignores
	// publishes - so shutdown must still reach it. A frame is delivered first so
	// the wait really is an Idle one (needFresh cleared) and not the fallback to
	// Wait that a mailbox with no frame yet gets.
	auto handoff = std::make_shared<Handoff>();

	handoff->mailbox.Publish(MakeFrame(1));
	PublishedFrame first;
	ASSERT_EQ(handoff->mailbox.Acquire(first), AcquireStatus::Frame) << "seed the held-frame state";

	handoff->mode = AcquireMode::Idle;

	std::thread consumer;
	ASSERT_TRUE(StartAndPark(consumer, handoff)) << "consumer never announced itself";

	handoff->mailbox.RequestStop();
	ASSERT_TRUE(WaitUntil(*handoff, [&] { return handoff->finished; }))
		<< "RequestStop must release an Idle consumer";
	consumer.join();

	EXPECT_EQ(handoff->status, AcquireStatus::Stopped);
	EXPECT_EQ(handoff->acquiredId, 0) << "a stopped Acquire must not take the pending slot";
}

// ============================================================================
// Invalidate: a frame published before a request must never be drawn after it
// ============================================================================

TEST(FrameMailboxTest, Invalidate_DropsThePendingFrameSoOnlyALaterPublishIsDrawn)
{
	// The reason Invalidate exists. A snapshot published before the request
	// describes the state the request replaced, so it must not reach the
	// renderer at all - not even once, and not even if the consumer had not got
	// to it yet.
	//
	// Every step runs against ONE mailbox, the one the consumer waits on. A
	// fresh mailbox would have needFresh set and no slot, so a consumer parked
	// there would block for its own reason and the probe below would prove
	// nothing about the drop.
	auto handoff = std::make_shared<Handoff>();

	handoff->mailbox.Publish(MakeFrame(1));
	handoff->mailbox.Invalidate();

	PublishedFrame out = MakeFrame(-1);
	EXPECT_EQ(handoff->mailbox.Acquire(out), AcquireStatus::Interrupted)
		<< "Invalidate must raise the wake so the request runs before any draw";
	EXPECT_EQ(out.snapshot.activeObjectId, -1) << "out must be untouched on Interrupted";

	// The dropped frame must be gone: a waiter on the same mailbox now has
	// nothing to take. Had the stale slot survived, this Acquire would return
	// frame 1 at once and the probe would fail.
	std::thread consumer;
	ASSERT_TRUE(StartAndPark(consumer, handoff)) << "consumer never announced itself";
	EXPECT_FALSE(FinishedWithin(*handoff, BLOCKED_PROBE_LIMIT))
		<< "the pre-Invalidate frame was still deliverable";

	handoff->mailbox.Publish(MakeFrame(2));
	ASSERT_TRUE(WaitUntil(*handoff, [&] { return handoff->finished; }))
		<< "the frame published after Invalidate was never delivered";
	consumer.join();

	EXPECT_EQ(handoff->status, AcquireStatus::Frame);
	EXPECT_EQ(handoff->acquiredId, 2) << "only a frame published after Invalidate may be drawn";
}

TEST(FrameMailboxTest, Invalidate_ForcesReuseAndIdleToWaitForAFreshFrame)
{
	// Reuse would happily redraw the held frame forever, which is exactly wrong
	// right after a request: the held frame predates it. Invalidate must demote
	// both Reuse and Idle to Wait until a fresh frame has been delivered.
	//
	// Both phases run against the one mailbox that was seeded and invalidated,
	// because that state is the whole subject: a consumer on a fresh mailbox
	// would block merely because it has never seen a frame.
	auto handoff = std::make_shared<Handoff>();

	handoff->mailbox.Publish(MakeFrame(1));
	PublishedFrame held;
	ASSERT_EQ(handoff->mailbox.Acquire(held, AcquireMode::Reuse), AcquireStatus::Frame);
	ASSERT_EQ(handoff->mailbox.Acquire(held, AcquireMode::Reuse), AcquireStatus::Repeat)
		<< "baseline: Reuse repeats rather than blocking";

	handoff->mailbox.Invalidate();
	EXPECT_EQ(handoff->mailbox.Acquire(held, AcquireMode::Reuse), AcquireStatus::Interrupted)
		<< "Invalidate raises the wake";

	// Reuse now waits instead of repeating.
	{
		handoff->mode = AcquireMode::Reuse;

		std::thread consumer;
		ASSERT_TRUE(StartAndPark(consumer, handoff)) << "consumer never announced itself (Reuse)";
		EXPECT_FALSE(FinishedWithin(*handoff, BLOCKED_PROBE_LIMIT))
			<< "Reuse repeated a frame that predates Invalidate";

		handoff->mailbox.Publish(MakeFrame(2));
		ASSERT_TRUE(WaitUntil(*handoff, [&] { return handoff->finished; }))
			<< "the fresh frame never reached the Reuse consumer";
		consumer.join();

		EXPECT_EQ(handoff->status, AcquireStatus::Frame) << "with needFresh set, Reuse waits like Wait";
		EXPECT_EQ(handoff->acquiredId, 2);
	}

	// Idle likewise behaves like Wait - it must take the fresh frame. Clear only
	// the per-Acquire record: the mailbox keeps the state phase 1 left behind.
	handoff->Reset();
	handoff->mailbox.Invalidate();
	EXPECT_EQ(handoff->mailbox.Acquire(held, AcquireMode::Idle), AcquireStatus::Interrupted);
	{
		handoff->mode = AcquireMode::Idle;

		std::thread consumer;
		ASSERT_TRUE(StartAndPark(consumer, handoff)) << "consumer never announced itself (Idle)";
		EXPECT_FALSE(FinishedWithin(*handoff, BLOCKED_PROBE_LIMIT))
			<< "Idle returned before the fresh frame existed";

		handoff->mailbox.Publish(MakeFrame(3));
		ASSERT_TRUE(WaitUntil(*handoff, [&] { return handoff->finished; }))
			<< "the fresh frame never reached the Idle consumer";
		consumer.join();

		EXPECT_EQ(handoff->status, AcquireStatus::Frame) << "with needFresh set, Idle waits like Wait";
		EXPECT_EQ(handoff->acquiredId, 3);
	}
}

// ============================================================================
// Requests travel with the frame
//
// A snapshot is state and may be dropped when a newer one arrives; a request is
// a command and may not. These pin that split: the snapshot half of a displaced
// or invalidated frame is gone, its requests are not, and they still run in
// posting order before the frame that replaced them.
// ============================================================================

TEST(FrameMailboxTest, Publish_PrependsTheDisplacedFramesRequestsInOrder)
{
	// Two frames published with nobody acquiring: the first is displaced. Its
	// snapshot must be replaced, but its requests must survive - in front of the
	// second frame's own, because they were posted first. A mailbox that dropped
	// them loses an upload; one that appended them behind the newer requests
	// executes a drop after the upload that belongs to the new scene.
	FrameMailbox mailbox;
	mailbox.Publish(MakeFrame(1, 2, {LightRequest(1), LightRequest(2)}));
	mailbox.Publish(MakeFrame(2, 2, {LightRequest(3)}));

	PublishedFrame out;
	ASSERT_EQ(mailbox.Acquire(out), AcquireStatus::Frame);
	EXPECT_EQ(out.snapshot.activeObjectId, 2) << "the newest snapshot must be the one delivered";
	EXPECT_EQ(RequestUids(out), (std::vector<int>{1, 2, 3}))
		<< "the displaced frame's requests must precede the newest frame's own, in posting order";
}

TEST(FrameMailboxTest, Publish_AfterAcquireCarriesNothingForward)
{
	// The carried list must be emptied by the Publish that hands it over, and a
	// frame that WAS acquired leaves nothing behind either: its requests were
	// consumed with it. A mailbox that kept them would run every request twice.
	FrameMailbox mailbox;
	mailbox.Publish(MakeRequestFrame(1, 1));

	PublishedFrame first;
	ASSERT_EQ(mailbox.Acquire(first), AcquireStatus::Frame);
	EXPECT_EQ(RequestUids(first), std::vector<int>{1});

	mailbox.Publish(MakeRequestFrame(2, 2));
	PublishedFrame second;
	ASSERT_EQ(mailbox.Acquire(second), AcquireStatus::Frame);
	EXPECT_EQ(second.snapshot.activeObjectId, 2);
	EXPECT_EQ(RequestUids(second), std::vector<int>{2})
		<< "request 1 already travelled with the acquired frame and must not repeat";
}

TEST(FrameMailboxTest, Invalidate_KeepsTheDroppedFramesRequestsForTheNextPublish)
{
	// Invalidate drops a snapshot whose camera a request just replaced. The
	// requests riding that snapshot are unrelated to the drop and must still run:
	// they are queued behind the very request that prompted the invalidate. They
	// go in front of the next frame's own requests when it is published.
	FrameMailbox mailbox;
	mailbox.Publish(MakeRequestFrame(1, 1));
	mailbox.Invalidate();

	PublishedFrame interrupted = MakeFrame(-1);
	EXPECT_EQ(mailbox.Acquire(interrupted), AcquireStatus::Interrupted)
		<< "Invalidate raises the wake so the request runs before any draw";
	EXPECT_EQ(interrupted.snapshot.activeObjectId, -1) << "out must be untouched on Interrupted";

	mailbox.Publish(MakeRequestFrame(2, 2));
	PublishedFrame out;
	ASSERT_EQ(mailbox.Acquire(out), AcquireStatus::Frame);
	EXPECT_EQ(out.snapshot.activeObjectId, 2) << "only a frame published after Invalidate may be drawn";
	EXPECT_EQ(RequestUids(out), (std::vector<int>{1, 2}))
		<< "the invalidated frame's request must run before the frame that replaced it";
}

TEST(FrameMailboxTest, Idle_TakesAFrameThatCarriesRequests)
{
	// A converged renderer parks in Idle and ignores publishes - but not one that
	// carries requests: those have to execute, and no later publish is coming to
	// carry them (a static viewport publishes only when something changed). The
	// frame is delivered without any wake, which is what proves the predicate
	// takes a request-carrying slot rather than merely not blocking.
	auto handoff  = std::make_shared<Handoff>();
	handoff->mode = AcquireMode::Idle;

	// Seed a delivered frame first, so this really is Idle and not the fallback to
	// Wait that a mailbox with no frame yet gets.
	handoff->mailbox.Publish(MakeFrame(1));
	PublishedFrame seed;
	ASSERT_EQ(handoff->mailbox.Acquire(seed), AcquireStatus::Frame) << "seed the held-frame state";

	std::thread consumer;
	ASSERT_TRUE(StartAndPark(consumer, handoff)) << "consumer never announced itself";

	handoff->mailbox.Publish(MakeRequestFrame(5, 42));
	ASSERT_TRUE(WaitUntil(*handoff, [&] { return handoff->finished; }))
		<< "Idle left a frame carrying requests in the slot, so they never ran";
	consumer.join();

	EXPECT_EQ(handoff->status, AcquireStatus::Frame) << "a request-carrying frame must end an Idle wait";
	EXPECT_EQ(handoff->acquiredId, 5);
	EXPECT_EQ(handoff->acquiredRequests, std::vector<int>{42}) << "the requests must travel with it";
}
