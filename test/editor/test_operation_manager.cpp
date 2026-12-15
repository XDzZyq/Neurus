/**
 * @file test_operation_manager.cpp
 * @brief Undo/redo history + operation replay tests (no GPU).
 *
 * These exercise the full Phase 1 slice through the real controller path:
 * a scene event mutates state AND records an operation, then Undo/Redo replay
 * synthesized inverse/forward events synchronously. Tests cover round-trip,
 * involution, recording suppression during replay, redo invalidation, and
 * stale-identity no-op.
 */

#include <gtest/gtest.h>

#include <memory>
#include <stdexcept>
#include <utility>
#include <vector>

#include "glm/glm.hpp"

#include "editor/controllers/ObjectController.hpp"
#include "editor/controllers/SceneController.hpp"
#include "editor/events/EventBus.hpp"
#include "editor/events/OperationEvents.hpp"
#include "editor/events/SceneEvents.hpp"
#include "editor/Input.hpp"
#include "asset/ResourceManager.hpp"
#include "shared/OperationTestAccess.hpp"
#include "editor/operations/OperationManager.hpp"
#include "editor/operations/SceneOperations.hpp"
#include "scene/Camera.hpp"
#include "scene/Light.hpp"
#include "scene/Mesh.hpp"
#include "scene/Scene.hpp"
#include "scene/ObjectID.hpp"
#include "core/RenderConfig.hpp"

using namespace neurus;

namespace {

/**
 * @brief UID used by the script-scope tests that assert buffering and commit only.
 *
 * Deliberately unpooled: those tests never claim replay semantics, which are
 * covered by ScriptControllerTest.RunBoundaryCreatesOneUndoableEdit.
 */
constexpr int kScriptUid = 9001;

struct ValueChanged
{
	int value;
	Operation::FailurePolicy policy;
};

/// A domain-free absolute transition for lifecycle and compensation tests.
class ValueOperation : public Operation
{
public:
	ValueOperation(int before, int after, FailurePolicy policy)
		: m_before(before), m_after(after), m_policy(policy) {}
	void Apply(OperationContext& ctx) override { ctx.events.Emit(ValueChanged{m_after, m_policy}); }
	std::unique_ptr<Operation> Inverse() const override
	{
		return std::make_unique<ValueOperation>(m_after, m_before, m_policy);
	}
	FailurePolicy OnFailure() const override { return m_policy; }
	std::string Label() const override { return "Change Value"; }
private:
	int m_before, m_after;
	FailurePolicy m_policy;
};

} // anonymous namespace

TEST(OperationLifecycle, RejectedStandaloneMutationCompensatesUnderReplayGuard)
{
	EventQueue events;
	OperationManager operations(events);
	int value = 0;
	bool reject = true;
	std::vector<std::string> boundaries;
	events.Subscribe<ValueChanged>([&](const auto& e) {
		const int before = std::exchange(value, e.value);
		operations.Submit(std::make_unique<ValueOperation>(before, value, e.policy));
	});
	events.Subscribe<editor::event::OperationCommitRequested>([&](const auto&) {
		boundaries.push_back("prepare");
		if (reject) throw std::invalid_argument("invalid domain state");
	});
	events.Subscribe<editor::event::OperationRollbackStarted>([&](const auto&) { boundaries.push_back("rollback"); });
	events.Subscribe<editor::event::OperationRollbackFinished>([&](const auto&) { boundaries.push_back("restored"); });
	EXPECT_THROW(events.Emit(ValueChanged{7, Operation::FailurePolicy::Rollback}), std::invalid_argument);
	EXPECT_EQ(value, 0);
	EXPECT_FALSE(operations.CanUndo());
	EXPECT_EQ(boundaries, (std::vector<std::string>{"prepare", "rollback", "restored"}));
	reject = false;
	events.Emit(ValueChanged{9, Operation::FailurePolicy::Retain});
	EXPECT_EQ(operations.GetUndoStack().size(), 1u);
	operations.Undo();
	EXPECT_EQ(value, 0);
}

TEST(OperationLifecycle, RejectedGroupCompensatesAtomicChangesAndRestoresRetainedValues)
{
	EventQueue events;
	OperationManager operations(events);
	int value = 0;
	bool reject = true;
	events.Subscribe<ValueChanged>([&](const auto& e) {
		const int before = std::exchange(value, e.value);
		operations.Submit(std::make_unique<ValueOperation>(before, value, e.policy));
	});
	events.Subscribe<editor::event::OperationCommitRequested>([&](const auto& e) {
		if (e.grouped && reject) throw std::invalid_argument("group rejected");
	});
	operations.BeginScriptScope("Retained draft");
	events.Emit(ValueChanged{1, Operation::FailurePolicy::Reapply});
	events.Emit(ValueChanged{2, Operation::FailurePolicy::Rollback});
	events.Emit(ValueChanged{3, Operation::FailurePolicy::Reapply});
	EXPECT_EQ(operations.EndScriptScope(), "group rejected");
	EXPECT_EQ(value, 3);
	ASSERT_EQ(operations.GetUndoStack().size(), 1u);
	reject = false;
	operations.Undo();
	EXPECT_EQ(value, 0);
	operations.Redo();
	EXPECT_EQ(value, 3);
}

TEST(OperationLifecycle, ReplayPublicationFailureCompensatesWithoutRecording)
{
	EventQueue events;
	OperationManager operations(events);
	int value = 0;
	int compensation = 0;
	events.Subscribe<ValueChanged>([&](const auto& e) {
		const int before = std::exchange(value, e.value);
		operations.Submit(std::make_unique<ValueOperation>(before, value, e.policy));
	});
	events.Subscribe<editor::event::OperationCommitRequested>([](const auto& e) {
		if (e.historyReplay) throw std::invalid_argument("publication rejected");
	});
	events.Subscribe<editor::event::OperationRollbackFinished>([&](const auto&) { ++compensation; });
	events.Emit(ValueChanged{4, Operation::FailurePolicy::Rollback});
	operations.Undo();
	EXPECT_EQ(value, 4);
	EXPECT_EQ(compensation, 1);
	EXPECT_FALSE(operations.CanUndo());
	EXPECT_FALSE(operations.CanRedo());
	events.Emit(ValueChanged{5, Operation::FailurePolicy::Retain});
	EXPECT_EQ(operations.GetUndoStack().size(), 1u);
}

TEST(OperationLifecycle, FailedInverseDoesNotRecordPartiallyCompensatedRollbackAsUndoableHistory)
{
	struct Changed { int uid; int value; };
	class AtomicEdit final : public RollbackOperation
	{
	public:
		AtomicEdit(int uid, int before, int after, bool failInverse = false)
			: uid(uid), before(before), after(after), failInverse(failInverse) {}
		void Apply(OperationContext& ctx) override
		{
			if (failInverse) throw std::runtime_error("deliberate inverse failure");
			ctx.events.Emit(Changed{uid, after});
		}
		std::unique_ptr<Operation> Inverse() const override
		{
			return std::make_unique<AtomicEdit>(uid, after, before, after == 1 && uid == 1);
		}
		std::string Label() const override { return "Atomic edit " + std::to_string(uid); }
	private:
		int uid, before, after;
		bool failInverse;
	};
	EventQueue events;
	OperationManager operations(events);
	int first = 0, second = 0, firstInverses = 0, secondInverses = 0;
	events.Subscribe<Changed>([&](const Changed& change) {
		(change.uid == 1 ? first : second) = change.value;
		if (change.value == 0) ++(change.uid == 1 ? firstInverses : secondInverses);
	});
	operations.BeginScriptScope("Failed atomic pair");
	events.Emit(Changed{1, 1});
	operations.Submit(std::make_unique<AtomicEdit>(1, 0, 1));
	events.Emit(Changed{2, 2});
	operations.Submit(std::make_unique<AtomicEdit>(2, 0, 2));
	const auto error = operations.EndScriptScope(false);
	EXPECT_NE(error.find("deliberate inverse failure"), std::string::npos) << error;
	EXPECT_EQ(first, 1);
	EXPECT_EQ(second, 0);
	EXPECT_EQ(firstInverses, 0);
	EXPECT_EQ(secondInverses, 1);
	EXPECT_TRUE(operations.GetUndoStack().empty()) << "Partial compensation must not be published as replayable history";
	operations.Undo();
	EXPECT_EQ(firstInverses, 0);
	EXPECT_EQ(secondInverses, 1) << "A second undo must not compensate the successful inverse twice";
}

TEST(OperationLifecycle, FailedInverseAfterAnotherAtomicRollbackDoesNotRecordMisleadingHistory)
{
	struct Changed { int uid; int value; };
	class AtomicEdit final : public RollbackOperation
	{
	public:
		AtomicEdit(int uid, int before, int after, bool fail)
			: uid(uid), before(before), after(after), fail(fail) {}
		void Apply(OperationContext& ctx) override
		{
			if (fail) throw std::runtime_error("second inverse failed");
			ctx.events.Emit(Changed{uid, after});
		}
		std::unique_ptr<Operation> Inverse() const override
		{
			return std::make_unique<AtomicEdit>(uid, after, before, uid == 2 && after == 2);
		}
		std::string Label() const override { return "Atomic edit " + std::to_string(uid); }
	private:
		int uid, before, after;
		bool fail;
	};
	EventQueue events;
	OperationManager operations(events);
	int first = 1, second = 2, firstInverses = 0, secondInverses = 0;
	events.Subscribe<Changed>([&](const Changed& e) {
		(e.uid == 1 ? first : second) = e.value;
		if (e.value == 0) ++(e.uid == 1 ? firstInverses : secondInverses);
	});
	operations.BeginScriptScope("Partially compensated pair");
	operations.Submit(std::make_unique<AtomicEdit>(2, 0, 2, false));
	operations.Submit(std::make_unique<AtomicEdit>(1, 0, 1, false));
	const auto error = operations.EndScriptScope(false);
	EXPECT_NE(error.find("second inverse failed"), std::string::npos) << error;
	EXPECT_EQ(first, 0);
	EXPECT_EQ(second, 2);
	EXPECT_EQ(firstInverses, 1);
	EXPECT_EQ(secondInverses, 0);
	EXPECT_FALSE(operations.CanUndo()) << "Already-compensated first edit must not be replayed as an undo entry";
	operations.Undo();
	EXPECT_EQ(firstInverses, 1);
	EXPECT_EQ(secondInverses, 0);
}

class OperationManagerTest : public ::testing::Test
{
protected:
	void SetUp() override
	{
		m_controller.Init(m_ctx);
		m_objectController.Init(m_ctx);

		m_mesh   = m_resources.Load<Mesh>();
		m_light  = m_resources.Load<Light>(POINTLIGHT, 10.0f, glm::vec3(1.0f));
		m_camera = m_resources.Load<Camera>();
		m_scene.UseMesh(m_mesh);
		m_scene.UseLight(m_light);
		m_scene.UseCamera(m_camera);
		m_scene.ActivateCamera(m_camera->GetObjectID());
	}

	void Process() { m_eventBus.Process(); }

	EventQueue m_eventBus;
	Scene m_scene;
	OperationManager m_operations{ m_eventBus };
	ResourceManager m_resources;
	RenderConfig m_config;
	ControllerContext m_ctx{ m_eventBus, m_resources, m_operations,
	                         [this]() { return &m_scene; },
	                         [this]() { return &m_config; } };
	SceneController m_controller;
	ObjectController m_objectController;
	std::shared_ptr<Mesh> m_mesh;
	std::shared_ptr<Light> m_light;
	std::shared_ptr<Camera> m_camera;
};

// --- Round-trip ------------------------------------------------------------

TEST_F(OperationManagerTest, LightPower_RoundTrip)
{
	m_eventBus.Enqueue(editor::intent::SetLightPower{ m_light->GetObjectID(), 42.0f });
	Process();
	EXPECT_FLOAT_EQ(m_light->light_power, 42.0f);
	ASSERT_TRUE(m_operations.CanUndo());
	EXPECT_FALSE(m_operations.CanRedo());

	m_operations.Undo();
	EXPECT_FLOAT_EQ(m_light->light_power, 10.0f);
	EXPECT_FALSE(m_operations.CanUndo());
	ASSERT_TRUE(m_operations.CanRedo());

	m_operations.Redo();
	EXPECT_FLOAT_EQ(m_light->light_power, 42.0f);
	EXPECT_TRUE(m_operations.CanUndo());
	EXPECT_FALSE(m_operations.CanRedo());
	m_operations.Undo();
	EXPECT_FALSE(m_operations.CanUndo());
	EXPECT_FLOAT_EQ(m_light->light_power, 10.0f);
}

// --- Stale identity ---------------------------------------------------------

TEST_F(OperationManagerTest, Apply_UnknownUid_IsNoOp)
{
	const float before = m_light->light_power;
	auto op = std::make_unique<SetLightPowerOp>(999999, 1.0f, 2.0f); // no object with this UID

	auto ctx = OperationTestAccess::Context(m_eventBus);
	op->Apply(ctx); // Resolve() -> nullptr -> safe no-op, must not crash.
	EXPECT_FLOAT_EQ(m_light->light_power, before);
}

// --- Empty stacks -----------------------------------------------------------

TEST_F(OperationManagerTest, Clear_EmptiesBothStacks)
{
	m_eventBus.Enqueue(editor::intent::SetLightPower{ m_light->GetObjectID(), 15.0f });
	Process();
	m_operations.Undo();
	ASSERT_TRUE(m_operations.CanRedo());

	m_operations.Clear();
	EXPECT_FALSE(m_operations.CanUndo());
	EXPECT_FALSE(m_operations.CanRedo());
	m_operations.Undo(); // no-op
	m_operations.Redo(); // no-op
	EXPECT_FALSE(m_operations.CanUndo());
	EXPECT_FALSE(m_operations.CanRedo());
}

// --- Camera pose (coupled transform) round-trip ----------------------------

TEST_F(OperationManagerTest, CameraPose_RoundTrip)
{
	const glm::vec3 startPos(0.0f, 5.0f, 0.0f);
	const glm::vec3 startTar(0.0f, 0.0f, 0.0f);
	m_camera->SetPosition(startPos);
	m_camera->SetTarPos(startTar);

	const glm::vec3 endPos(2.0f, 5.0f, 1.0f);
	const glm::vec3 endTar(1.0f, 0.0f, 0.0f);

	// Simulate a recorded navigation: state already moved to end, op records it.
	m_camera->SetPosition(endPos);
	m_camera->SetTarPos(endTar);
	m_operations.Submit(std::make_unique<CameraTransformOp>(
		m_camera->GetObjectID(),
		CameraPose{ startPos, startTar },
		CameraPose{ endPos, endTar }));

	m_operations.Undo();
	EXPECT_EQ(m_camera->GetPosition(), startPos);
	EXPECT_EQ(m_camera->cam_tar, startTar);

	m_operations.Redo();
	EXPECT_EQ(m_camera->GetPosition(), endPos);
	EXPECT_EQ(m_camera->cam_tar, endTar);
}

// --- Merge coalescing -------------------------------------------------------

TEST_F(OperationManagerTest, CameraZoom_DirectionChange_BreaksMerge)
{
	const int uid = m_camera->GetObjectID();
	const glm::vec3 a(0.0f, 5.0f, 0.0f);
	const glm::vec3 b(0.0f, 4.0f, 0.0f);
	const glm::vec3 c(0.0f, 3.0f, 0.0f);
	const glm::vec3 tar(0.0f, 0.0f, 0.0f);

	// Zoom in twice, then zoom back OUT: the direction change must break the
	// merge, producing two undo entries (merged zoom-in run + zoom-out run).
	m_operations.Submit(std::make_unique<CameraZoomOp>(uid, CameraPose{ a, tar }, CameraPose{ b, tar }));
	m_operations.Submit(std::make_unique<CameraZoomOp>(uid, CameraPose{ b, tar }, CameraPose{ c, tar }));
	m_operations.Submit(std::make_unique<CameraZoomOp>(uid, CameraPose{ c, tar }, CameraPose{ b, tar }));

	ASSERT_TRUE(m_operations.CanUndo());

	// Two undos empty the stack: the zoom-out, then the merged zoom-in.
	m_operations.Undo();
	EXPECT_TRUE(m_operations.CanUndo());
	m_operations.Undo();
	EXPECT_FALSE(m_operations.CanUndo());
	EXPECT_EQ(m_camera->GetPosition(), a);
	m_operations.Redo();
	EXPECT_EQ(m_camera->GetPosition(), c);
}

TEST_F(OperationManagerTest, DifferentKeys_DoNotMerge)
{
	const float original = m_camera->cam_pers;
	m_eventBus.Enqueue(editor::intent::SetCameraFov{ m_camera->GetObjectID(), 40.0f });
	Process();
	m_eventBus.Enqueue(editor::intent::SetLightPower{ m_light->GetObjectID(), 25.0f });
	Process();

	// Two different-key edits are two entries: two undos to clear.
	ASSERT_TRUE(m_operations.CanUndo());
	m_operations.Undo();
	EXPECT_TRUE(m_operations.CanUndo());
	m_operations.Undo();
	EXPECT_FALSE(m_operations.CanUndo());
	EXPECT_FLOAT_EQ(m_camera->cam_pers, original);
	m_operations.Redo();
	EXPECT_FLOAT_EQ(m_camera->cam_pers, 40.0f);
}

// --- Selection undo/redo ----------------------------------------------------

TEST_F(OperationManagerTest, Selection_MultiSelect_RoundTrip)
{
	// Select mesh, then shift-add the light.
	m_eventBus.Enqueue(editor::intent::SelectObject{ m_mesh->GetObjectID(), 0 });
	Process();
	m_eventBus.Enqueue(editor::intent::SelectObject{ m_light->GetObjectID(), Input::Mod_Shift });
	Process();
	EXPECT_EQ(m_scene.selections.GetSelectionCount(), 2u);
	EXPECT_TRUE(m_scene.selections.IsSelected(m_mesh.get()));
	EXPECT_TRUE(m_scene.selections.IsSelected(m_light.get()));

	// Undo removes only the multi-select step (back to mesh only).
	m_operations.Undo();
	EXPECT_EQ(m_scene.selections.GetSelectionCount(), 1u);
	EXPECT_TRUE(m_scene.selections.IsSelected(m_mesh.get()));
	EXPECT_FALSE(m_scene.selections.IsSelected(m_light.get()));

	// Redo re-adds the light.
	m_operations.Redo();
	EXPECT_EQ(m_scene.selections.GetSelectionCount(), 2u);
	EXPECT_TRUE(m_scene.selections.IsSelected(m_light.get()));
}

TEST_F(OperationManagerTest, Selection_DoesNotClearRedo)
{
	// Record a real edit, then undo it so a redo is pending.
	m_eventBus.Enqueue(editor::intent::SetLightPower{ m_light->GetObjectID(), 42.0f });
	Process();
	m_operations.Undo();
	EXPECT_FLOAT_EQ(m_light->light_power, 10.0f);
	ASSERT_TRUE(m_operations.CanRedo());

	// A selection change is transparent: it appends to undo but MUST keep the
	// pending redo intact (the key property of PreservesRedo()).
	m_eventBus.Enqueue(editor::intent::SelectObject{ m_mesh->GetObjectID(), 0 });
	Process();
	EXPECT_TRUE(m_scene.selections.IsSelected(m_mesh.get()));
	ASSERT_TRUE(m_operations.CanRedo());

	// Redo still restores the undone edit.
	m_operations.Redo();
	EXPECT_FLOAT_EQ(m_light->light_power, 42.0f);
}

TEST_F(OperationManagerTest, RealEdit_ClearsRedo_AfterSelection)
{
	// Undo a real edit (redo pending), interleave a selection, then a real edit.
	m_eventBus.Enqueue(editor::intent::SetLightPower{ m_light->GetObjectID(), 42.0f });
	Process();
	m_operations.Undo();
	ASSERT_TRUE(m_operations.CanRedo());

	m_eventBus.Enqueue(editor::intent::SelectObject{ m_mesh->GetObjectID(), 0 });
	Process();
	ASSERT_TRUE(m_operations.CanRedo()); // selection preserved redo

	// A branching edit still discards the redo timeline.
	m_eventBus.Enqueue(editor::intent::SetLightPower{ m_light->GetObjectID(), 88.0f });
	Process();
	EXPECT_FALSE(m_operations.CanRedo());
}

// --- Bounded undo depth -----------------------------------------------------

TEST_F(OperationManagerTest, BoundedUndoDepth_EvictsOldestEntries)
{
	// A manager capped at 3 entries: submitting 5 distinct edits keeps only the
	// newest 3; the two oldest are evicted from the front.
	OperationManager capped{ m_eventBus, 3 };

	const int uid = m_light->GetObjectID();
	for (int i = 1; i <= 5; ++i)
		capped.Submit(std::make_unique<SetLightPowerOp>(
			uid, static_cast<float>(i), static_cast<float>(i + 1)));

	const HistoryView view = capped.GetHistoryView();
	ASSERT_EQ(view.undo.size(), 3u); // only the newest 3 survive

	// Exactly three undos exhaust the (bounded) stack — no more, no less.
	capped.Undo();
	capped.Undo();
	capped.Undo();
	EXPECT_FALSE(capped.CanUndo());
}

// --- Replay exception safety ------------------------------------------------

namespace {

/** @brief Operation whose Apply always throws — exercises replay phase cleanup. */
class ThrowingOp : public Operation
{
public:
	void Apply(OperationContext&) override { throw std::runtime_error("boom"); }
	std::unique_ptr<Operation> Inverse() const override
	{
		return std::make_unique<ThrowingOp>();
	}
	std::string Label() const override { return "Throwing"; }
};

/** A safe, atomic refusal can be retried without changing either stack. */
class RefusingOp : public Operation
{
public:
	explicit RefusingOp(bool& blocked) : m_blocked(blocked) {}
	void Apply(OperationContext&) override
	{
		if (m_blocked) throw ReplayRefused("resource still in use");
	}
	std::unique_ptr<Operation> Inverse() const override
	{
		return std::make_unique<RefusingOp>(m_blocked);
	}
	std::string Label() const override { return "Refusing"; }
private:
	bool& m_blocked;
};

/** Counts mutations and can reject compensation independently of replay. */
class CompositeStepOp : public Operation
{
public:
	CompositeStepOp(int& value, bool& blockCompensation, bool inverse = false)
		: m_value(value), m_blockCompensation(blockCompensation), m_inverse(inverse) {}
	void Apply(OperationContext&) override
	{
		if (!m_inverse && m_blockCompensation)
			throw ReplayRefused("compensation refused");
		m_value += m_inverse ? -1 : 1;
	}
	std::unique_ptr<Operation> Inverse() const override
	{
		return std::make_unique<CompositeStepOp>(m_value, m_blockCompensation, !m_inverse);
	}
	std::string Label() const override { return "Composite step"; }
private:
	int& m_value;
	bool& m_blockCompensation;
	bool m_inverse;
};

} // anonymous namespace

TEST_F(OperationManagerTest, ExceptionDuringUndo_DoesNotKillRecording)
{
	// A throwing op sits on top of the stack.
	m_operations.Submit(std::make_unique<ThrowingOp>());
	ASSERT_TRUE(m_operations.CanUndo());

	// Replay contains handler exceptions: Undo() must NOT throw, the failed
	// inverse must NOT be pushed to redo, and the replay phase is restored —
	// otherwise every later Submit() is silently suppressed and the whole undo
	// system appears dead.
	m_operations.Undo();
	ASSERT_FALSE(m_operations.CanUndo());
	EXPECT_FALSE(m_operations.CanRedo()); // failed op dropped, not moved to redo

	// A fresh edit must still record after the failed undo.
	m_eventBus.Enqueue(editor::intent::SetLightPower{ m_light->GetObjectID(), 7.0f });
	Process();
	EXPECT_TRUE(m_operations.CanUndo());

	// And undo of the fresh edit still applies correctly.
	m_operations.Undo();
	EXPECT_FLOAT_EQ(m_light->light_power, 10.0f);
}

TEST_F(OperationManagerTest, ExceptionDuringRedo_DoesNotPushToUndo)
{
	// Seed a throwing op on the redo stack (as a failed inverse would be).
	std::vector<std::unique_ptr<Operation>> redo;
	redo.push_back(std::make_unique<ThrowingOp>());
	m_operations.RestoreHistory({}, std::move(redo));
	ASSERT_TRUE(m_operations.CanRedo());

	// Redo must not throw, and the failed forward op must not be pushed to undo.
	m_operations.Redo();
	EXPECT_FALSE(m_operations.CanRedo());
	EXPECT_FALSE(m_operations.CanUndo());
}

TEST_F(OperationManagerTest, AtomicPreMutationRefusalRetainsUndoAndRedoForRetry)
{
	bool blocked = true;
	m_operations.Submit(std::make_unique<RefusingOp>(blocked));
	const auto undoBefore = m_operations.GetHistoryView();
	m_operations.Undo();
	EXPECT_EQ(m_operations.GetHistoryView().undo, undoBefore.undo);
	EXPECT_EQ(m_operations.GetHistoryView().redo, undoBefore.redo);
	EXPECT_EQ(m_operations.GetHistoryView().revision, undoBefore.revision);
	blocked = false;
	m_operations.Undo();
	ASSERT_FALSE(m_operations.CanUndo());
	ASSERT_TRUE(m_operations.CanRedo());
	blocked = true;
	const auto redoBefore = m_operations.GetHistoryView();
	m_operations.Redo();
	EXPECT_EQ(m_operations.GetHistoryView().undo, redoBefore.undo);
	EXPECT_EQ(m_operations.GetHistoryView().redo, redoBefore.redo);
	EXPECT_EQ(m_operations.GetHistoryView().revision, redoBefore.revision);
	blocked = false;
	m_operations.Redo();
	EXPECT_TRUE(m_operations.CanUndo());
	EXPECT_FALSE(m_operations.CanRedo());
}

TEST_F(OperationManagerTest, CompositeFirstChildRefusalRetainsHistoryForRetry)
{
	bool blocked = true;
	std::vector<std::unique_ptr<Operation>> children;
	children.push_back(std::make_unique<RefusingOp>(blocked));
	m_operations.Submit(std::make_unique<CompositeOp>(std::move(children)));
	const auto before = m_operations.GetHistoryView();
	m_operations.Undo();
	EXPECT_EQ(m_operations.GetHistoryView().undo, before.undo);
	EXPECT_EQ(m_operations.GetHistoryView().redo, before.redo);
	EXPECT_EQ(m_operations.GetHistoryView().revision, before.revision);
	blocked = false;
	m_operations.Undo();
	EXPECT_FALSE(m_operations.CanUndo());
	EXPECT_TRUE(m_operations.CanRedo());
}

TEST_F(OperationManagerTest, CompositeRefusalAfterPriorMutationDropsBrokenItem)
{
	bool blocked = true;
	bool blockCompensation = false;
	int value = 1; // Forward composite has already applied its first mutation.
	std::vector<std::unique_ptr<Operation>> children;
	children.push_back(std::make_unique<RefusingOp>(blocked));
	children.push_back(std::make_unique<CompositeStepOp>(value, blockCompensation));
	m_operations.Submit(std::make_unique<CompositeOp>(std::move(children)));
	m_operations.Undo(); // Inverse step mutates; next child refuses; step compensates.
	EXPECT_EQ(value, 1);
	EXPECT_FALSE(m_operations.CanUndo());
	EXPECT_FALSE(m_operations.CanRedo());
}

TEST_F(OperationManagerTest, CompositeCompensationRefusalDropsBrokenItem)
{
	bool blocked = true;
	bool blockCompensation = true;
	int value = 1;
	std::vector<std::unique_ptr<Operation>> children;
	children.push_back(std::make_unique<RefusingOp>(blocked));
	children.push_back(std::make_unique<CompositeStepOp>(value, blockCompensation));
	m_operations.Submit(std::make_unique<CompositeOp>(std::move(children)));
	EXPECT_NO_THROW(m_operations.Undo()); // A failed compensation is not a safe refusal.
	EXPECT_EQ(value, 0); // The step's inverse ran, but restoring it was refused.
	EXPECT_FALSE(m_operations.CanUndo());
	EXPECT_FALSE(m_operations.CanRedo());
}

// --- Script scope: one run, one undo step -----------------------------------

/**
 * @test A script write to a mergeable property must not fold into the entry the
 *       previous live edit left on the stack: the run boundary stops coalescing
 *       even when the MergeKey matches exactly.
 */
TEST_F(OperationManagerTest, ScriptScopeDoesNotMergeWithThePreviousEntry)
{
	const int uid = m_camera->GetObjectID();
	const float original = m_camera->cam_pers;

	// A live panel edit on the same camera, same op type, same MergeKey.
	m_camera->ChangeCamPersp(40.0f);
	m_operations.Submit(std::make_unique<CameraFovOp>(uid, original, 40.0f));

	m_operations.BeginScriptScope();
	m_camera->ChangeCamPersp(55.0f);
	m_operations.Submit(std::make_unique<CameraFovOp>(uid, 40.0f, 55.0f));
	m_operations.EndScriptScope();

	ASSERT_EQ(m_operations.GetUndoStack().size(), 2u);

	// One undo leaves the first entry's recorded end state (40), not 55: it kept
	// its own value instead of swallowing the script write.
	m_operations.Undo();
	EXPECT_FLOAT_EQ(m_camera->cam_pers, 40.0f);
	ASSERT_TRUE(m_operations.CanUndo());
	m_operations.Undo();
	EXPECT_FLOAT_EQ(m_camera->cam_pers, original);
}

/**
 * @test A script run names itself in the History panel: the default "Run Script"
 *       on the undo list, and again on the redo list after Undo - never the first
 *       child's label.
 */
TEST_F(OperationManagerTest, ScriptRun_IsLabelledInUndoAndRedo)
{
	m_operations.BeginScriptScope();
	m_operations.Submit(std::make_unique<SetPositionOp>(
		m_mesh->GetObjectID(), glm::vec3(0.0f), glm::vec3(1.0f, 0.0f, 0.0f)));
	m_operations.EndScriptScope();

	ASSERT_EQ(m_operations.GetHistoryView().undo.size(), 1u);
	EXPECT_EQ(m_operations.GetHistoryView().undo.back(), "Run Script");

	m_operations.Undo();
	ASSERT_EQ(m_operations.GetHistoryView().redo.size(), 1u);
	EXPECT_EQ(m_operations.GetHistoryView().redo.front(), "Run Script");
}

/**
 * @test A composite that is not a script run still reports its first child's
 *       label, so existing History text (an add or delete step) does not change.
 */
TEST_F(OperationManagerTest, Composite_KeepsTheFirstChildLabel)
{
	std::vector<std::unique_ptr<Operation>> edits;
	edits.push_back(std::make_unique<SetPositionOp>(
		m_mesh->GetObjectID(), glm::vec3(0.0f), glm::vec3(1.0f, 0.0f, 0.0f)));
	edits.push_back(std::make_unique<SetRotationOp>(
		m_mesh->GetObjectID(), glm::vec3(0.0f), glm::vec3(0.0f, 0.0f, 45.0f)));
	m_operations.Submit(std::make_unique<CompositeOp>(std::move(edits)));

	ASSERT_EQ(m_operations.GetHistoryView().undo.size(), 1u);
	EXPECT_EQ(m_operations.GetHistoryView().undo.back(), "Move");
}

TEST_F(OperationManagerTest, EmptyScriptScopeCreatesNoEntry)
{
	m_operations.BeginScriptScope();
	m_operations.EndScriptScope();
	EXPECT_TRUE(m_operations.GetUndoStack().empty());
}

TEST_F(OperationManagerTest, Clear_DropsAnOpenScriptBuffer)
{
	m_operations.BeginScriptScope();
	m_operations.Submit(std::make_unique<SetPositionOp>(kScriptUid, glm::vec3(0.0f), glm::vec3(1.0f, 0.0f, 0.0f)));

	// New/Load wipes the history mid-scope: the buffered op must go with it
	// instead of surfacing as a step in the next document.
	m_operations.Clear();
	m_operations.EndScriptScope();

	EXPECT_TRUE(m_operations.GetUndoStack().empty());
	EXPECT_FALSE(m_operations.CanUndo());
}
