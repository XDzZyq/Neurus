/**
 * @file test_graph.cpp
 * @brief Unit tests for the DAG node-graph template classes (Graph.hpp).
 */

#include <gtest/gtest.h>

#include "core/Graph.hpp"
#include "core/ThreadPool.hpp"

#include <atomic>
#include <chrono>
#include <functional>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

using namespace neurus;

// ============================================================================
// Test type aliases — use simple types for clarity
// ============================================================================

using SData    = float;          ///< Socket payload is a scalar float.
using NData    = std::string;    ///< Node payload is an operation label.
using SockIn   = SocketIn<SData, NData>;
using SockOut  = SocketOut<SData, NData>;
using NodeT    = Node<SData, NData>;
using GraphT   = Graph<SData, NData>;

// Wire a raw output→input edge directly, bypassing Graph::Connect's cycle
// rejection. Now that Connect keeps the graph acyclic by construction, this is
// the only way to build a cyclic graph — used to exercise the traversal-time
// cycle guards that still backstop Connect against sockets wired by hand.
static void ForceEdge(SockOut* out, SockIn* in)
{
	out->targets.push_back(in);
	in->incoming.from = out;
}

// ============================================================================
// Preset node → graph adoption
// ============================================================================

TEST(PresetTest, MoveNodeIntoGraph)
{
	auto preset = std::make_unique<NodeT>();
	EXPECT_TRUE(preset->name.empty());
	EXPECT_EQ(preset->InputCount(), 0u);
	EXPECT_EQ(preset->OutputCount(), 0u);
	preset->name = "Multiply";
	preset->data = "x * y";
	auto* inRaw  = preset->AddInput("lhs");
	auto* outRaw = preset->AddOutput("product");

	ASSERT_NE(inRaw, nullptr);
	ASSERT_NE(outRaw, nullptr);
	EXPECT_EQ(inRaw->data, 0.0f);
	EXPECT_FALSE(inRaw->IsConnected());
	EXPECT_EQ(inRaw->name, "lhs");
	EXPECT_EQ(outRaw->name, "product");
	ASSERT_EQ(inRaw->owner, preset.get());
	ASSERT_EQ(outRaw->owner, preset.get());

	GraphT g;
	auto* adopted = g.AddNode(std::move(preset));

	EXPECT_EQ(adopted->name, "Multiply");
	EXPECT_EQ(adopted->data, "x * y");
	EXPECT_EQ(adopted->InputCount(), 1u);
	EXPECT_EQ(adopted->OutputCount(), 1u);

	// Owner pointers should still be valid (same heap address)
	EXPECT_EQ(inRaw->owner, adopted);
	EXPECT_EQ(outRaw->owner, adopted);
}

// ============================================================================
// Graph — connection tests
// ============================================================================

class GraphTest : public ::testing::Test
{
protected:
	void SetUp() override
	{
		m_a = m_graph.AddNode("A", "node A");
		m_b = m_graph.AddNode("B", "node B");
		m_c = m_graph.AddNode("C", "node C");

		m_aOut = m_a->AddOutput("a→");
		m_bIn  = m_b->AddInput("→b");
		m_bOut = m_b->AddOutput("b→");
		m_cIn  = m_c->AddInput("→c");
	}

	GraphT    m_graph;
	NodeT*    m_a = nullptr;
	NodeT*    m_b = nullptr;
	NodeT*    m_c = nullptr;
	SockOut*  m_aOut = nullptr;
	SockIn*   m_bIn  = nullptr;
	SockOut*  m_bOut = nullptr;
	SockIn*   m_cIn  = nullptr;
};

TEST_F(GraphTest, ConnectionsSeesFanOutAndSkipsUnconnected)
{
	ASSERT_TRUE(m_graph.Connect(m_aOut, m_bIn));
	ASSERT_TRUE(m_graph.Connect(m_aOut, m_cIn));
	(void)m_b->AddInput("free");  // an unconnected input is not a connection

	const auto connections = m_graph.Connections();
	ASSERT_EQ(connections.size(), 2u);
	EXPECT_EQ(connections[0]->from, m_aOut);
	EXPECT_EQ(connections[0]->to, m_bIn);
	EXPECT_EQ(connections[1]->from, m_aOut);
	EXPECT_EQ(connections[1]->to, m_cIn);

	EXPECT_EQ(connections, m_graph.Connections());
	EXPECT_EQ(m_aOut->FanOut(), 2u);
}

TEST_F(GraphTest, ConnectReverseEdgeAllowedAfterDisconnect)
{
	// Reversing an edge is legal once the forward edge is gone: a → b, then
	// disconnect and connect b → a.
	auto* aIn = m_a->AddInput("aIn");
	EXPECT_FALSE(m_graph.Connect(m_aOut, aIn));
	EXPECT_FALSE(m_graph.HasCycle());
	ASSERT_TRUE(m_graph.Connect(m_aOut, m_bIn));   // a → b
	EXPECT_FALSE(m_graph.Connect(m_bOut, aIn));     // b → a rejected while a→b lives
	EXPECT_FALSE(m_graph.Connect(m_aOut, m_bIn));
	EXPECT_EQ(m_aOut->FanOut(), 1u);
	m_graph.Disconnect(m_aOut, m_bIn);
	EXPECT_EQ(m_bIn->incoming.from, nullptr);
	EXPECT_EQ(m_aOut->FanOut(), 0u);
	EXPECT_TRUE(m_graph.Connect(m_bOut, aIn));      // now legal
	EXPECT_FALSE(m_graph.HasCycle());
}

TEST_F(GraphTest, ConnectAutoBreakOldSource)
{
	// m_bIn gets connected to m_aOut
	ASSERT_TRUE(m_graph.Connect(m_aOut, m_bIn));

	// Create another output and connect it to m_bIn — old connection should break
	auto* cOut = m_c->AddOutput("c→");
	EXPECT_TRUE(m_graph.Connect(cOut, m_bIn));

	EXPECT_EQ(m_bIn->incoming.from, cOut);
	EXPECT_EQ(m_aOut->targets.size(), 0u);  // old edge removed
}

TEST_F(GraphTest, RemoveNodeBreaksConnections)
{
	// a → b → c
	ASSERT_TRUE(m_graph.Connect(m_aOut, m_bIn));
	ASSERT_TRUE(m_graph.Connect(m_bOut, m_cIn));

	// Remove middle node b
	EXPECT_TRUE(m_graph.RemoveNode(m_b));
	EXPECT_EQ(m_graph.NodeCount(), 2u);

	// a's output should be disconnected from b (b is gone)
	EXPECT_EQ(m_aOut->targets.size(), 0u);

	// c's input should be disconnected
	EXPECT_EQ(m_cIn->incoming.from, nullptr);
}

// ============================================================================
// Topological sort
// ============================================================================

TEST_F(GraphTest, TopologicalSortDiamond)
{
	// a → b, a → c, b → d, c → d
	auto* d     = m_graph.AddNode("D", "node D");
	auto* bOut  = m_b->AddOutput("b→");
	auto* cOut  = m_c->AddOutput("c→");
	auto* dIn1  = d->AddInput("→d1");
	auto* dIn2  = d->AddInput("→d2");

	ASSERT_TRUE(m_graph.Connect(m_aOut, m_bIn));   // a → b
	ASSERT_TRUE(m_graph.Connect(m_aOut, m_cIn));   // a → c  (fan-out)
	ASSERT_TRUE(m_graph.Connect(bOut, dIn1));       // b → d
	ASSERT_TRUE(m_graph.Connect(cOut, dIn2));       // c → d

	auto sorted = m_graph.TopologicalSort();
	ASSERT_EQ(sorted.size(), 4u);

	// a must come first (zero in-degree)
	EXPECT_EQ(sorted[0], m_a);

	// b and c can come in either order after a, but both before d
	auto posA = std::find(sorted.begin(), sorted.end(), m_a);
	auto posB = std::find(sorted.begin(), sorted.end(), m_b);
	auto posC = std::find(sorted.begin(), sorted.end(), m_c);
	auto posD = std::find(sorted.begin(), sorted.end(), d);

	EXPECT_LT(posA, posB);
	EXPECT_LT(posA, posC);
	EXPECT_LT(posB, posD);
	EXPECT_LT(posC, posD);
	EXPECT_EQ(sorted.back(), d);
	EXPECT_FALSE(m_graph.HasCycle());
	EXPECT_TRUE(m_graph.CyclicNodes().empty());
}

TEST_F(GraphTest, SortIncludesAllNodesWithoutEdges)
{
	GraphT graph;
	EXPECT_TRUE(graph.TopologicalSort().empty());
	auto* first = graph.AddNode("first");
	EXPECT_EQ(graph.TopologicalSort(), (std::vector<NodeT*>{first}));
	auto* second = graph.AddNode("second");
	auto* third = graph.AddNode("third");
	const auto sorted = graph.TopologicalSort();
	ASSERT_EQ(sorted.size(), 3u);
	for (auto* node : {first, second, third})
		EXPECT_NE(std::find(sorted.begin(), sorted.end(), node), sorted.end());
}

// ============================================================================
// Cycle detection
// ============================================================================

TEST_F(GraphTest, HasCycleDirectCycle)
{
	// a → b → a. Connect() now rejects the closing edge, so force it raw to
	// exercise the traversal-time cycle guard behind Connect.
	auto* aIn = m_a->AddInput("aIn");
	ASSERT_TRUE(m_graph.Connect(m_aOut, m_bIn));   // a → b
	EXPECT_FALSE(m_graph.Connect(m_bOut, aIn));     // b → a rejected (would cycle)
	ForceEdge(m_bOut, aIn);                          // force the cycle anyway

	EXPECT_TRUE(m_graph.HasCycle());
	EXPECT_THROW(m_graph.TopologicalSort(), std::runtime_error);

	const auto cyclic = m_graph.CyclicNodes();
	ASSERT_EQ(cyclic.size(), 2u);
	EXPECT_NE(std::find(cyclic.begin(), cyclic.end(), m_a), cyclic.end());
	EXPECT_NE(std::find(cyclic.begin(), cyclic.end(), m_b), cyclic.end());
	EXPECT_EQ(std::find(cyclic.begin(), cyclic.end(), m_c), cyclic.end());
}

TEST_F(GraphTest, HasCycleThreeNodeCycle)
{
	// a → b → c → a.
	auto* aIn = m_a->AddInput("aIn");
	auto* cOut = m_c->AddOutput("c→");  // was m_bOut

	ASSERT_TRUE(m_graph.Connect(m_aOut, m_bIn));   // a → b
	ASSERT_TRUE(m_graph.Connect(m_bOut, m_cIn));   // b → c
	EXPECT_FALSE(m_graph.Connect(cOut, aIn));       // c → a rejected (would cycle)
	ForceEdge(cOut, aIn);                            // force the cycle anyway

	EXPECT_TRUE(m_graph.HasCycle());
}

// ============================================================================
// SequentialTraverse — serial dependency-ordered visitor
// ============================================================================

TEST_F(GraphTest, SequentialTraverseVisitsEachOnceInDependencyOrder)
{
	// a → b, a → c, b → d, c → d: every producer must precede its consumer,
	// and each node is visited exactly once.
	auto* d    = m_graph.AddNode("D", "node D");
	auto* bOut = m_b->AddOutput("b→");
	auto* cOut = m_c->AddOutput("c→");
	auto* dIn1 = d->AddInput("→d1");
	auto* dIn2 = d->AddInput("→d2");
	ASSERT_TRUE(m_graph.Connect(m_aOut, m_bIn));
	ASSERT_TRUE(m_graph.Connect(m_aOut, m_cIn));
	ASSERT_TRUE(m_graph.Connect(bOut, dIn1));
	ASSERT_TRUE(m_graph.Connect(cOut, dIn2));

	std::vector<NodeT*>             order;
	std::unordered_map<NodeT*, int> visitCount;
	m_graph.SequentialTraverse([&](NodeT* n)
	{
		order.push_back(n);
		++visitCount[n];
	});

	ASSERT_EQ(order.size(), 4u);
	for (auto* n : { m_a, m_b, m_c, d })
		EXPECT_EQ(visitCount[n], 1) << "node " << n->name;

	auto pos = [&](NodeT* n) {
		return std::find(order.begin(), order.end(), n) - order.begin();
	};
	EXPECT_LT(pos(m_a), pos(m_b));
	EXPECT_LT(pos(m_a), pos(m_c));
	EXPECT_LT(pos(m_b), pos(d));
	EXPECT_LT(pos(m_c), pos(d));
}

TEST_F(GraphTest, SequentialTraversePropagatesVisitException)
{
	// A → B → C: B throws, so C must never run and the error propagates.
	auto* bOut = m_b->AddOutput("b→");
	auto* cIn2 = m_c->AddInput("→c2");
	ASSERT_TRUE(m_graph.Connect(m_aOut, m_bIn));
	ASSERT_TRUE(m_graph.Connect(bOut, cIn2));

	std::unordered_set<NodeT*> done;
	EXPECT_THROW(
		m_graph.SequentialTraverse([&](NodeT* node)
		{
			if (node == m_b)
				throw std::runtime_error("boom");
			done.insert(node);
		}),
		std::runtime_error);

	EXPECT_EQ(done.count(m_a), 1u);  // ran before the failure
	EXPECT_EQ(done.count(m_c), 0u);  // downstream of the failed node → skipped
}

// ============================================================================
// ParallelTraverse — completion-driven dependency executor
// ============================================================================

namespace {

// Minimal Executor: runs each submitted task synchronously on the caller's
// thread. Exercises ParallelTraverse's dependency logic deterministically,
// with no threading in play.
struct InlineExecutor
{
	void submit(const std::function<void()>& task) { task(); }
};

// Direct producers of `node` = owners of each connected input socket's source.
std::vector<NodeT*> ProducersOf(NodeT* node)
{
	std::vector<NodeT*> producers;
	for (const auto& in : node->inputs)
		if (in->incoming.from && in->incoming.from->owner)
			producers.push_back(in->incoming.from->owner);
	return producers;
}

} // anonymous namespace

TEST_F(GraphTest, TraversalVisitsOnlyRegisteredNodes)
{
	GraphT graph;
	InlineExecutor executor;
	auto unexpected = [](NodeT*) { ADD_FAILURE() << "visited a node of an empty graph"; };
	graph.SequentialTraverse(unexpected);
	graph.ParallelTraverse(unexpected, executor);
	auto* only = graph.AddNode("only");
	int visits = 0;
	graph.ParallelTraverse([&](NodeT* node) {
		EXPECT_EQ(node, only);
		++visits;
	}, executor);
	EXPECT_EQ(visits, 1);
}

TEST_F(GraphTest, ParallelTraverseInlineVisitsEachNodeOnceAfterProducers)
{
	// Diamond A → {B, C} → D on the synchronous executor.
	auto* d    = m_graph.AddNode("D", "node D");
	auto* bOut = m_b->AddOutput("b→");
	auto* cOut = m_c->AddOutput("c→");
	auto* dIn1 = d->AddInput("→d1");
	auto* dIn2 = d->AddInput("→d2");
	ASSERT_TRUE(m_graph.Connect(m_aOut, m_bIn));
	ASSERT_TRUE(m_graph.Connect(m_aOut, m_cIn));
	ASSERT_TRUE(m_graph.Connect(bOut, dIn1));
	ASSERT_TRUE(m_graph.Connect(cOut, dIn2));

	std::unordered_map<NodeT*, int>   visitCount;
	std::unordered_set<NodeT*>        done;

	InlineExecutor exec;
	m_graph.ParallelTraverse([&](NodeT* node)
	{
		// Every direct producer must have finished before we are visited.
		for (NodeT* p : ProducersOf(node))
			EXPECT_TRUE(done.count(p) == 1) << node->name << " ran before " << p->name;
		++visitCount[node];
		done.insert(node);
	}, exec);

	// Exactly once per node, all four reached.
	EXPECT_EQ(visitCount.size(), 4u);
	for (auto* n : { m_a, m_b, m_c, d })
		EXPECT_EQ(visitCount[n], 1) << "node " << n->name;
}

TEST_F(GraphTest, CyclicGraphRejectsTraversalBeforeVisiting)
{
	// a → b → a: never drains, so it must be rejected up front (no hang).
	// Connect() rejects the closing edge, so force it raw.
	auto* aIn = m_a->AddInput("aIn");
	ASSERT_TRUE(m_graph.Connect(m_aOut, m_bIn));
	EXPECT_FALSE(m_graph.Connect(m_bOut, aIn));
	ForceEdge(m_bOut, aIn);

	auto unexpected = [](NodeT*) { ADD_FAILURE() << "visited a node in a cyclic graph"; };
	InlineExecutor executor;
	EXPECT_THROW(m_graph.SequentialTraverse(unexpected), std::runtime_error);
	EXPECT_THROW(m_graph.ParallelTraverse(unexpected, executor), std::runtime_error);
}

TEST_F(GraphTest, ParallelTraverseRethrowsFirstVisitException)
{
	// A → B → C: B throws, so C must never run and the error propagates.
	auto* bOut = m_b->AddOutput("b→");
	auto* cIn2 = m_c->AddInput("→c2");
	ASSERT_TRUE(m_graph.Connect(m_aOut, m_bIn));
	ASSERT_TRUE(m_graph.Connect(bOut, cIn2));

	std::unordered_set<NodeT*> done;
	std::mutex                 mtx;

	InlineExecutor exec;
	EXPECT_THROW(
		m_graph.ParallelTraverse([&](NodeT* node)
		{
			if (node == m_b)
				throw std::runtime_error("boom");
			std::lock_guard<std::mutex> lk(mtx);
			done.insert(node);
		}, exec),
		std::runtime_error);

	EXPECT_EQ(done.count(m_a), 1u);  // ran before the failure
	EXPECT_EQ(done.count(m_c), 0u);  // downstream of the failed node → skipped
}

TEST_F(GraphTest, ParallelTraversePoolHonoursDependenciesUnderConcurrency)
{
	// Wide diamond: A → {B, C, E} → D, run many times on a real pool. Each
	// visit asserts its producers already finished; every node runs exactly
	// once. Repeating hammers the readiness bookkeeping for races.
	auto* e    = m_graph.AddNode("E", "node E");
	auto* d    = m_graph.AddNode("D", "node D");
	auto* bOut = m_b->AddOutput("b→");
	auto* cOut = m_c->AddOutput("c→");
	auto* eIn  = e->AddInput("→e");
	auto* eOut = e->AddOutput("e→");
	auto* dIn1 = d->AddInput("→d1");
	auto* dIn2 = d->AddInput("→d2");
	auto* dIn3 = d->AddInput("→d3");
	ASSERT_TRUE(m_graph.Connect(m_aOut, m_bIn));
	ASSERT_TRUE(m_graph.Connect(m_aOut, m_cIn));
	ASSERT_TRUE(m_graph.Connect(m_aOut, eIn));
	ASSERT_TRUE(m_graph.Connect(bOut, dIn1));
	ASSERT_TRUE(m_graph.Connect(cOut, dIn2));
	ASSERT_TRUE(m_graph.Connect(eOut, dIn3));

	ThreadPool pool(4);

	for (int iter = 0; iter < 50; ++iter)
	{
		std::mutex                      mtx;
		std::unordered_set<NodeT*>      done;
		std::unordered_map<NodeT*, int> visitCount;

		m_graph.ParallelTraverse([&](NodeT* node)
		{
			auto producers = ProducersOf(node);
			{
				std::lock_guard<std::mutex> lk(mtx);
				for (NodeT* p : producers)
					EXPECT_EQ(done.count(p), 1u)
						<< node->name << " ran before producer " << p->name;
			}
			// A little work so overlapping visits actually interleave.
			std::this_thread::sleep_for(std::chrono::microseconds(50));
			{
				std::lock_guard<std::mutex> lk(mtx);
				++visitCount[node];
				done.insert(node);
			}
		}, pool);

		ASSERT_EQ(visitCount.size(), 5u) << "iter " << iter;
		for (auto* n : { m_a, m_b, m_c, e, d })
			EXPECT_EQ(visitCount[n], 1) << "node " << n->name << " iter " << iter;
	}
}

TEST_F(GraphTest, ParallelTraversePoolRunsIndependentNodesConcurrently)
{
	// Three independent sources (no edges) on a 3-worker pool should overlap:
	// peak observed concurrency must exceed 1. Each visit holds briefly so the
	// workers genuinely coincide.
	std::atomic<int> inside{ 0 };
	std::atomic<int> peak{ 0 };

	ThreadPool pool(3);
	m_graph.ParallelTraverse([&](NodeT*)
	{
		int cur = ++inside;
		int prev = peak.load();
		while (cur > prev && !peak.compare_exchange_weak(prev, cur)) {}
		std::this_thread::sleep_for(std::chrono::milliseconds(5));
		--inside;
	}, pool);

	EXPECT_GT(peak.load(), 1) << "independent nodes should run in parallel";
}

TEST_F(GraphTest, ParallelTraversePoolRethrowsAndTerminates)
{
	// Pool path must also capture a visit exception, stop feeding the
	// frontier, drain in-flight work, and rethrow — without hanging.
	auto* bOut = m_b->AddOutput("b→");
	auto* cIn2 = m_c->AddInput("→c2");
	ASSERT_TRUE(m_graph.Connect(m_aOut, m_bIn));
	ASSERT_TRUE(m_graph.Connect(bOut, cIn2));

	std::atomic<bool> sawC{ false };
	ThreadPool pool(2);
	EXPECT_THROW(
		m_graph.ParallelTraverse([&](NodeT* node)
		{
			if (node == m_b)
				throw std::runtime_error("boom");
			if (node == m_c)
				sawC = true;
		}, pool),
		std::runtime_error);

	EXPECT_FALSE(sawC.load()) << "node downstream of failure must be skipped";
}

// ============================================================================
// TraversalHook — shouldVisit + extraPredecessors
// ============================================================================

TEST_F(GraphTest, ParallelTraverseHookShouldVisitSkipsNodeButVisitsSuccessors)
{
	// A → B → C: skipping B must leave its successors running in dependency
	// order (A before C), with B never handed to the visitor.
	auto* bOut = m_b->AddOutput("b→");
	auto* cIn2 = m_c->AddInput("→c2");
	ASSERT_TRUE(m_graph.Connect(m_aOut, m_bIn));
	ASSERT_TRUE(m_graph.Connect(bOut, cIn2));

	auto run = [&](auto& exec)
	{
		std::mutex                      mtx;
		std::vector<NodeT*>             order;
		std::unordered_map<NodeT*, int> visitCount;

		GraphT::TraversalHook hook;
		hook.shouldVisit = [&](const NodeT& node) { return &node != m_b; };

		m_graph.ParallelTraverse([&](NodeT* node)
		{
			std::lock_guard<std::mutex> lk(mtx);
			order.push_back(node);
			++visitCount[node];
		}, exec, &hook);

		EXPECT_EQ(visitCount.count(m_b), 0u);
		EXPECT_EQ(visitCount[m_a], 1);
		EXPECT_EQ(visitCount[m_c], 1);
		ASSERT_EQ(order.size(), 2u);
		EXPECT_EQ(order[0], m_a);
		EXPECT_EQ(order[1], m_c);
	};

	InlineExecutor inlineExec;
	run(inlineExec);

	ThreadPool pool(2);
	for (int iter = 0; iter < 20; ++iter)
	{
		SCOPED_TRACE(iter);
		run(pool);
	}
}

TEST_F(GraphTest, ParallelTraverseHookExtraPredecessorsOrderIndependentNodes)
{
	// No socket edges: the hook orders A before B; C stays unconstrained.
	auto run = [&](auto& exec)
	{
		std::mutex                      mtx;
		std::vector<NodeT*>             order;
		std::unordered_map<NodeT*, int> visitCount;

		GraphT::TraversalHook hook;
		hook.extraPredecessors = [&](const NodeT& node) -> std::vector<const NodeT*>
		{
			if (&node == m_b)
				return { m_a };
			return {};
		};

		m_graph.ParallelTraverse([&](NodeT* node)
		{
			std::lock_guard<std::mutex> lk(mtx);
			order.push_back(node);
			++visitCount[node];
		}, exec, &hook);

		EXPECT_EQ(visitCount.size(), 3u);
		for (auto* n : { m_a, m_b, m_c })
			EXPECT_EQ(visitCount[n], 1) << "node " << n->name;
		ASSERT_EQ(order.size(), 3u);
		auto pos = [&](NodeT* n) {
			return std::find(order.begin(), order.end(), n) - order.begin();
		};
		EXPECT_LT(pos(m_a), pos(m_b));
	};

	InlineExecutor inlineExec;
	run(inlineExec);

	ThreadPool pool(4);
	for (int iter = 0; iter < 20; ++iter)
	{
		SCOPED_TRACE(iter);
		run(pool);
	}
}

TEST_F(GraphTest, TraversalHookExtraPredecessorsDedupeExistingEdges)
{
	// A → B already exists as a socket edge; repeating A as an extra
	// predecessor (twice) must not double-count the dependency.
	ASSERT_TRUE(m_graph.Connect(m_aOut, m_bIn));

	GraphT::TraversalHook hook;
	hook.extraPredecessors = [&](const NodeT& node) -> std::vector<const NodeT*>
	{
		if (&node == m_b)
			return { m_a, m_a };
		return {};
	};

	std::vector<NodeT*> order;
	std::unordered_map<NodeT*, int> visitCount;
	m_graph.SequentialTraverse([&](NodeT* node)
	{
		order.push_back(node);
		++visitCount[node];
	}, &hook);

	EXPECT_EQ(visitCount.size(), 3u);
	for (auto* n : { m_a, m_b, m_c })
		EXPECT_EQ(visitCount[n], 1) << "node " << n->name;
	ASSERT_EQ(order.size(), 3u);
	auto pos = [&](NodeT* n) {
		return std::find(order.begin(), order.end(), n) - order.begin();
	};
	EXPECT_LT(pos(m_a), pos(m_b));

	InlineExecutor exec;
	order.clear();
	visitCount.clear();
	m_graph.ParallelTraverse([&](NodeT* node)
	{
		order.push_back(node);
		++visitCount[node];
	}, exec, &hook);

	EXPECT_EQ(visitCount.size(), 3u);
	for (auto* n : { m_a, m_b, m_c })
		EXPECT_EQ(visitCount[n], 1) << "node " << n->name;
	ASSERT_EQ(order.size(), 3u);
	EXPECT_LT(pos(m_a), pos(m_b));
}

TEST_F(GraphTest, TraversalHookRejectsInvalidExtraPredecessorsBeforeVisiting)
{
	// A, B, C are independent; the hook injects a bad predecessor for B.
	NodeT outsider;
	InlineExecutor exec;

	auto expectRejected = [&](std::function<std::vector<const NodeT*>(const NodeT&)> extra)
	{
		GraphT::TraversalHook hook;
		hook.extraPredecessors = std::move(extra);
		int visits = 0;
		auto visit = [&](NodeT*) { ++visits; };

		EXPECT_THROW(m_graph.SequentialTraverse(visit, &hook), std::runtime_error);
		EXPECT_THROW(m_graph.ParallelTraverse(visit, exec, &hook), std::runtime_error);
		EXPECT_EQ(visits, 0);
	};

	// Null predecessor.
	expectRejected([&](const NodeT& node) -> std::vector<const NodeT*>
	{
		if (&node == m_b)
			return { nullptr };
		return {};
	});

	// Predecessor outside the graph.
	expectRejected([&](const NodeT& node) -> std::vector<const NodeT*>
	{
		if (&node == m_b)
			return { &outsider };
		return {};
	});

	// Self predecessor.
	expectRejected([&](const NodeT& node) -> std::vector<const NodeT*>
	{
		if (&node == m_b)
			return { &node };
		return {};
	});

	// Extra-predecessor cycle: A requires B and B requires A.
	expectRejected([&](const NodeT& node) -> std::vector<const NodeT*>
	{
		if (&node == m_a)
			return { m_b };
		if (&node == m_b)
			return { m_a };
		return {};
	});
}

TEST_F(GraphTest, TraversalHookCycleErrorNamesCyclicNodes)
{
	GraphT::TraversalHook hook;
	hook.extraPredecessors = [&](const NodeT& node) -> std::vector<const NodeT*>
	{
		if (&node == m_a)
			return { m_b };
		if (&node == m_b)
			return { m_a };
		return {};
	};

	try
	{
		m_graph.SequentialTraverse([](NodeT*) { ADD_FAILURE() << "visited cyclic node"; },
			&hook);
		ADD_FAILURE() << "expected std::runtime_error";
	}
	catch (const std::runtime_error& error)
	{
		const std::string message = error.what();
		EXPECT_NE(message.find(m_a->name), std::string::npos) << message;
		EXPECT_NE(message.find(m_b->name), std::string::npos) << message;
	}
}

TEST_F(GraphTest, SequentialTraverseHookSkipsAndHonoursExtraPredecessors)
{
	// Independent A, B, C, D; hook orders A → B → D. A is skipped by
	// shouldVisit, but its successor chain still runs in order.
	GraphT graph;
	NodeT* a = graph.AddNode("A");
	NodeT* b = graph.AddNode("B");
	NodeT* c = graph.AddNode("C");
	NodeT* d = graph.AddNode("D");

	GraphT::TraversalHook hook;
	hook.shouldVisit = [&](const NodeT& node) { return &node != a; };
	hook.extraPredecessors = [&](const NodeT& node) -> std::vector<const NodeT*>
	{
		if (&node == b)
			return { a };
		if (&node == d)
			return { b };
		return {};
	};

	std::vector<NodeT*>             order;
	std::unordered_map<NodeT*, int> visitCount;
	graph.SequentialTraverse([&](NodeT* node)
	{
		order.push_back(node);
		++visitCount[node];
	}, &hook);

	EXPECT_EQ(visitCount.count(a), 0u);
	EXPECT_EQ(visitCount[b], 1);
	EXPECT_EQ(visitCount[c], 1);
	EXPECT_EQ(visitCount[d], 1);
	ASSERT_EQ(order.size(), 3u);
	auto pos = [&](NodeT* n) {
		return std::find(order.begin(), order.end(), n) - order.begin();
	};
	EXPECT_LT(pos(b), pos(d));
}
