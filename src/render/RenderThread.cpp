/**
 * @file RenderThread.cpp
 * @brief RenderThread implementation: the loop, the control queue and shutdown.
 *
 * The design and the loop itself live in RenderThread.hpp; this file only spells
 * out the ordering the header promises - fence-first, resize coalescing, the
 * request-carrying publish, and the broken-promise shutdown path.
 */

#include "RenderThread.hpp"

#include "render_api/RenderContext.hpp"

#include "core/Log.hpp"

#include <algorithm>
#include <exception>
#include <stdexcept>
#include <utility>
#include <variant>
#include <vector>

namespace neurus
{

RenderThread::RenderThread(IFrameRenderer& renderer)
	: m_renderer(renderer)
{
}

RenderThread::~RenderThread()
{
	Stop();
}

void RenderThread::Start()
{
	// At most once: a second launch would leave two threads driving one
	// renderer, the exact single-owner rule this type exists to enforce.
	if (m_started)
	{
		NEURUS_ERR("[RenderThread] Start() called more than once - ignoring");
		return;
	}

	m_started = true;
	m_running = true;
	m_thread  = std::thread([this] { Run(); });
}

void RenderThread::Stop()
{
	// Never launched: no loop will ever drain the control queue, so stop
	// accepting messages and destroy any already posted. Their promises break
	// here rather than leaving a caller waiting on a thread that never runs.
	if (!m_started)
	{
		std::lock_guard<std::mutex> lock(m_acceptMutex);
		m_accepting = false;
		m_control.TakeAll();  // destroyed at scope exit -> broken promises
		return;
	}

	// Idempotent: RequestStop() is sticky and join() is skipped once the thread
	// has already been joined, so a second Stop() (e.g. from the destructor
	// after an explicit Stop()) is harmless.
	m_mailbox.RequestStop();
	if (m_thread.joinable())
		m_thread.join();
}

bool RenderThread::Running() const
{
	return m_running.load();
}

void RenderThread::Publish(RenderFrameSnapshot&& snapshot)
{
	PublishedFrame frame;
	frame.snapshot = std::move(snapshot);

	// Take the queue under the same lock Post() appends under, so the split
	// between "this tick" and "the next one" is a single point in time: a request
	// posted before this call rides this frame, one posted after it rides the next.
	{
		std::lock_guard<std::mutex> lock(m_postMutex);
		frame.requests.swap(m_posted);
	}

	m_mailbox.Publish(std::move(frame));
}

void RenderThread::Post(render::RenderRequest&& request)
{
	// Queued for the next Publish, which attaches it to that frame: the request
	// then executes with the snapshot of the tick that posted it. Waking or
	// invalidating here would be wrong in both directions - a wake with no frame
	// to draw only makes the loop wait again, and an invalidate would discard a
	// frame this request does not make stale.
	std::lock_guard<std::mutex> lock(m_postMutex);
	m_posted.push_back(std::move(request));
}

void RenderThread::PostResize(uint32_t width, uint32_t height, ResizePhase phase)
{
	// Both the drag and its release need a snapshot with the new projection.
	PostControl(ResizeControl{width, height, phase}, true);
}

void RenderThread::PostNeuralBackend(NeuralBackend backend)
{
	PostControl(NeuralBackendControl{backend}, true);
}

std::future<void> RenderThread::PostSurfaceChange(const vk::raii::SurfaceKHR& surface)
{
	SurfaceChangeControl control;
	control.surface = &surface;

	// Take the future before the message is moved away: once posted, the
	// message belongs to the control queue (or is already destroyed).
	std::future<void> future = control.done.get_future();
	PostControl(std::move(control), true);  // a new swapchain restarts accumulation
	return future;
}

std::future<uint32_t> RenderThread::PostPick(float u, float v)
{
	PickControl control;
	control.u = u;
	control.v = v;

	// Plain wake: a pick reads the ID buffer, so it must neither discard a
	// pending frame nor force a fresh one.
	std::future<uint32_t> future = control.objectId.get_future();
	PostControl(std::move(control), false);
	return future;
}

void RenderThread::PostScreenshot(bool allAttachments, std::filesystem::path directory)
{
	ScreenshotControl control;
	control.allAttachments = allAttachments;
	control.directory      = std::move(directory);

	// Plain wake: the screenshot reads whatever was drawn last.
	PostControl(std::move(control), false);
}

std::future<bool> RenderThread::PostScreenshotSync(bool allAttachments,
                                                   std::filesystem::path directory)
{
	SyncScreenshotControl control;
	control.allAttachments = allAttachments;
	control.directory      = std::move(directory);
	control.done           = std::make_shared<std::promise<bool>>();

	std::future<bool> future = control.done->get_future();
	PostControl(std::move(control), false);
	return future;
}

RendererStatus RenderThread::Status() const
{
	std::lock_guard<std::mutex> lock(m_statusMutex);
	return m_status;
}

void RenderThread::PostControl(RenderControl&& message, bool restartAccumulation)
{
	{
		std::lock_guard<std::mutex> lock(m_acceptMutex);

		// Rejected after the loop has ended: let the message (and any promise it
		// carries) be destroyed as the argument goes out of scope, so a waiting
		// caller sees a broken promise instead of hanging on a dead thread.
		if (!m_accepting)
			return;

		m_control.Push(std::move(message));
	}

	// Enqueue first, THEN signal: the mailbox's ordering contract makes the
	// message visible to the consumer draining on Interrupted. Resizes and
	// surface changes also drop the held frame, since they restart accumulation.
	if (restartAccumulation)
		m_mailbox.Invalidate();
	else
		m_mailbox.Wake();
}

void RenderThread::Run()
{
	// Report the starting extent before the first frame, so a Status() query
	// between Start() and the first draw already reflects the swapchain size.
	PublishExtent();

	// One try around the whole loop: a renderer exception is a fault that keeps
	// recurring, so fail loud once and leave rather than spam it every frame.
	try
	{
		for (;;)
		{
			// Fence first: a control message may replace or read a resource the
			// previous frame's submission still uses, so wait for the slot before
			// draining it. An Interrupted iteration does not draw, so the loop
			// waits here again before the next drain. Requests are not gated on
			// this: the loop only queues them, and DrawFrame executes them after
			// its own fence wait - a closed slot leaves them queued for the next
			// draw, as it always has.
			if (m_renderer.WaitForFrameSlot())
				DrainControl();

			// Ask the renderer how much work the next draw is worth before
			// deciding how long to wait. Sample can redraw the frame already
			// held; Overlay waits for the fresh frame a render::RedrawOverlaysRequest
			// always arrives with; Idle parks until a control message or a
			// request-carrying frame arrives; Retry waits because the last draw
			// produced nothing (no camera, acquire failure) and must not spin.
			AcquireMode mode = AcquireMode::Wait;
			switch (m_renderer.NextWork())
			{
			case FrameWork::Sample:  mode = AcquireMode::Reuse; break;
			case FrameWork::Overlay: mode = AcquireMode::Wait;  break;
			case FrameWork::Idle:    mode = AcquireMode::Idle;  break;
			case FrameWork::Retry:   mode = AcquireMode::Wait;  break;
			}

			const AcquireStatus status = m_mailbox.Acquire(m_frame, mode);
			if (status == AcquireStatus::Stopped)
				break;
			if (status == AcquireStatus::Interrupted)
				continue;

			// Frame or Repeat. On Frame the requests the tick posted travel ahead
			// of their snapshot: handing them over first is what makes a request
			// execute before the frame it belongs to is drawn, and clearing them
			// is what keeps a Repeat draw - which reuses the held frame - from
			// posting them a second time.
			if (status == AcquireStatus::Frame)
			{
				for (render::RenderRequest& request : m_frame.requests)
					m_renderer.Post(std::move(request));
				m_frame.requests.clear();
			}

			// On Repeat nothing was moved into m_frame, so it still holds the last
			// snapshot - exactly what a Sample draw wants.
			RenderContext ctx;
			ctx.snapshot = &m_frame.snapshot;
			const FrameProfile& profile = m_renderer.DrawFrame(ctx);
			const auto extent = m_renderer.GetExtent();

			std::lock_guard<std::mutex> lock(m_statusMutex);
			m_status.profile = profile;
			m_status.extent = extent;
		}
	}
	catch (const std::exception& e)
	{
		NEURUS_ERR("[RenderThread] render loop aborted: " << e.what());
	}
	catch (...)
	{
		NEURUS_ERR("[RenderThread] render loop aborted: unknown exception");
	}

	// Both exits (stop and escaped exception) land here. Stop accepting and
	// destroy whatever is still queued so every pending promise breaks and no
	// caller is left waiting.
	{
		std::lock_guard<std::mutex> lock(m_acceptMutex);
		m_accepting = false;
		m_control.TakeAll();  // destroyed at scope exit -> broken promises
	}

	// Drain the graphics queue on the way out: this thread owns every frame
	// submit, so the idle must happen here, not on the thread that joins us.
	try
	{
		m_renderer.WaitIdle();
	}
	catch (const std::exception& e)
	{
		NEURUS_ERR("[RenderThread] WaitIdle on shutdown failed: " << e.what());
	}
	catch (...)
	{
		NEURUS_ERR("[RenderThread] WaitIdle on shutdown failed: unknown exception");
	}

	m_running = false;
}

void RenderThread::DrainControl()
{
	std::vector<RenderControl> batch = m_control.TakeAll();

	// Coalesce resizes: rebuilding the swapchain is expensive and only the final
	// size matters, so only the LAST ResizeControl in the batch runs. Every
	// other message keeps its FIFO position, so a pick posted after the resize
	// still reads the extent that resize produced.
	size_t lastResize = batch.size();
	for (size_t i = 0; i < batch.size(); ++i)
	{
		if (std::holds_alternative<ResizeControl>(batch[i]))
			lastResize = i;
	}

	for (size_t i = 0; i < batch.size(); ++i)
	{
		RenderControl& message = batch[i];

		if (std::holds_alternative<ResizeControl>(message) && i != lastResize)
			continue;  // superseded by a later resize in this same batch

		if (auto* resize = std::get_if<ResizeControl>(&message))
		{
			// No promise to carry the failure, so report it and keep going.
			try
			{
				m_renderer.HandleResize(resize->width, resize->height, resize->phase);
				PublishExtent();
			}
			catch (const std::exception& e)
			{
				NEURUS_ERR("[RenderThread] resize failed: " << e.what());
			}
		}
		else if (auto* neural = std::get_if<NeuralBackendControl>(&message))
		{
			m_renderer.HandleNeuralBackend(neural->backend);
		}
		else if (auto* surface = std::get_if<SurfaceChangeControl>(&message))
		{
			// A null surface is a caller error; surface it through the promise
			// rather than dereferencing null, so the waiting caller sees it.
			if (!surface->surface)
			{
				surface->done.set_exception(std::make_exception_ptr(
					std::invalid_argument("[RenderThread] SurfaceChangeControl with null surface")));
				continue;
			}

			try
			{
				m_renderer.HandleSurfaceChange(*surface->surface);
				PublishExtent();
				surface->done.set_value();
			}
			catch (...)
			{
				surface->done.set_exception(std::current_exception());
			}
		}
		else if (auto* pick = std::get_if<PickControl>(&message))
		{
			try
			{
				const vk::Extent2D extent = m_renderer.GetExtent();
				if (extent.width == 0 || extent.height == 0)
				{
					// No swapchain to read: 0 is the same "background" an
					// out-of-bounds read returns, so the caller needs no branch.
					pick->objectId.set_value(0);
				}
				else
				{
					// Map the normalised position onto the extent and clamp to
					// the last valid pixel, so u/v of exactly 1.0 stays in range.
					const float u = std::clamp(pick->u, 0.0f, 1.0f);
					const float v = std::clamp(pick->v, 0.0f, 1.0f);
					const uint32_t x =
						std::min(static_cast<uint32_t>(u * extent.width), extent.width - 1);
					const uint32_t y =
						std::min(static_cast<uint32_t>(v * extent.height), extent.height - 1);
					pick->objectId.set_value(m_renderer.ReadIDBufferPixel(x, y));
				}
			}
			catch (...)
			{
				pick->objectId.set_exception(std::current_exception());
			}
		}
		else if (auto* screenshot = std::get_if<ScreenshotControl>(&message))
		{
			try
			{
				m_renderer.CaptureScreenshot(screenshot->allAttachments, screenshot->directory);
			}
			catch (const std::exception& e)
			{
				NEURUS_ERR("[RenderThread] screenshot failed: " << e.what());
			}
		}
		else if (auto* syncScreenshot = std::get_if<SyncScreenshotControl>(&message))
		{
			if (!syncScreenshot->done)
				continue;
			try
			{
				m_renderer.CaptureScreenshot(syncScreenshot->allAttachments, syncScreenshot->directory);
				syncScreenshot->done->set_value(true);
			}
			catch (...)
			{
				try
				{
					syncScreenshot->done->set_exception(std::current_exception());
				}
				catch (...)
				{
					NEURUS_ERR("[RenderThread] sync screenshot promise was already satisfied");
				}
			}
		}
	}
}

void RenderThread::PublishExtent()
{
	// Query outside the status lock: GetExtent() is a renderer call, and the
	// status mutex only guards the slot it lands in.
	const vk::Extent2D extent = m_renderer.GetExtent();

	std::lock_guard<std::mutex> lock(m_statusMutex);
	m_status.extent = extent;
}

} // namespace neurus
