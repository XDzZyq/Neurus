/**
 * @file test_render_graph.cpp
 * @brief Wave 1 unit tests for the RenderGraph scaffolding.
 *
 * Scope: pure topology / declaration validation. No Vulkan calls: MockPass
 * inherits `Pass` and overrides `GetIO()` to describe its image I/O; its
 * Record() is a no-op. Barrier and descriptor auto-injection are Wave 2+
 * concerns and covered by GPU tests there.
 */

#include <gtest/gtest.h>

#include "render/render_graph/RenderGraph.hpp"
#include "render/passes/NeuralPass.hpp"
#include "render/passes/Pass.hpp"
#include "render/resources/ShaderGPU.hpp"
#include "render/RenderCache.hpp"
#include "shared/TestVulkanShared.hpp"

#include <cstdint>
#include <string>
#include <vector>

using namespace neurus;

namespace {

// ---------------------------------------------------------------------------
// MockPass — CPU-only stub satisfying Pass and returning a hand-built PassIO.
// ---------------------------------------------------------------------------
class MockPass : public Pass
{
public:
	MockPass(std::string name,
	         std::vector<AttachmentName> reads,
	         std::vector<AttachmentName> writes)
	    : Pass()
	{
		m_io.name = std::move(name);
		uint32_t binding = 0;
		for (auto r : reads)  m_io.reads .push_back({r, binding++});
		binding = 0;
		for (auto w : writes) m_io.writes.push_back({w, binding++});
	}

	// --- Pass ---
	PassStats Record(vk::CommandBuffer, RenderCache&, const RenderContext&) override { return {}; }
	PassIO GetIO() const override { return m_io; }

private:
	PassIO m_io;
};

// ---------------------------------------------------------------------------
// ShaderPass - a MockPass that reports uploaded shaders, so the legacy
// single-argument AddPass must refuse it instead of dropping its ports.
// ---------------------------------------------------------------------------
class ShaderPass : public MockPass
{
public:
	ShaderPass(std::string name,
	           std::vector<AttachmentName> reads,
	           std::vector<AttachmentName> writes)
	    : MockPass(std::move(name), std::move(reads), std::move(writes))
	{
	}

	std::vector<const ShaderGPU*> GetShaders() const override { return {nullptr}; }
};

// ---------------------------------------------------------------------------
// CounterPass - mirrors real passes: it reports draw/dispatch counts by
// returning a PassStats from Record() (passes stay stateless).
// ---------------------------------------------------------------------------
class CounterPass : public Pass
{
public:
	CounterPass(std::string name,
	            std::vector<AttachmentName> reads,
	            std::vector<AttachmentName> writes)
	    : Pass()
	{
		m_io.name = std::move(name);
		uint32_t binding = 0;
		for (auto r : reads)  m_io.reads .push_back({r, binding++});
		binding = 0;
		for (auto w : writes) m_io.writes.push_back({w, binding++});
	}

	// --- Pass ---
	PassStats Record(vk::CommandBuffer, RenderCache&, const RenderContext&) override
	{
		// Simulate a pass issuing two draws + one dispatch.
		return {/*drawCalls=*/2, /*dispatches=*/1};
	}
	PassIO GetIO() const override { return m_io; }

private:
	PassIO m_io;
};

} // anonymous namespace

TEST(RenderGraphTest, AddPassDeclaresSockets)
{
	MockPass p("mock",
	           /*reads=*/  {AttachmentName::Position, AttachmentName::Normal},
	           /*writes=*/ {AttachmentName::HDRColor});

	RenderGraph g;
	EXPECT_THROW(g.AddPass(nullptr), std::runtime_error);
	auto* node = g.AddPass(&p);

	ASSERT_NE(node, nullptr);
	EXPECT_EQ(node->InputCount(),  2u);
	EXPECT_EQ(node->OutputCount(), 1u);
	EXPECT_EQ(node->data.Pass()->pass, static_cast<Pass*>(&p));
}

TEST(RenderGraphTest, AddPassRejectsUploadedShaderPassWithoutPorts)
{
	ShaderPass p("shader pass", {}, {});

	RenderGraph g;
	try
	{
		g.AddPass(&p);
		FAIL() << "expected the single-argument AddPass to reject an uploaded-shader pass";
	}
	catch (const std::runtime_error& error)
	{
		const std::string message = error.what();
		EXPECT_NE(message.find("explicit ports"), std::string::npos) << message;
	}
	EXPECT_EQ(g.PassCount(), 0u);
}

TEST(RenderGraphTest, ConnectRequiresMatchingDeclaredAttachments)
{
	MockPass producer("producer", {}, {AttachmentName::Position, AttachmentName::HDRColor});
	MockPass consumer("consumer", {AttachmentName::Position, AttachmentName::Normal}, {});
	RenderGraph graph;
	auto* output = graph.AddPass(&producer);
	auto* input = graph.AddPass(&consumer);
	EXPECT_FALSE(graph.Connect(output, AttachmentName::Normal, input));
	EXPECT_FALSE(graph.Connect(output, AttachmentName::HDRColor, input));
	ASSERT_TRUE(graph.Connect(output, AttachmentName::Position, input));
	EXPECT_FALSE(graph.Connect(output, AttachmentName::Position, input));
}

TEST(RenderGraphTest, CompileAllowsExternalInputs)
{
	// An input with no in-graph producer is "external" (produced by a
	// RenderCache attachment or a legacy pass during incremental migration).
	// Compile() must accept it rather than treating it as an error.
	MockPass consumer("cons", {AttachmentName::Position}, {});

	RenderGraph g;
	auto* cn = g.AddPass(&consumer);

	g.Compile();

	const auto& order = g.CompiledOrder();
	ASSERT_EQ(order.size(), 1u);
	EXPECT_EQ(order[0], cn);
}

// ---------------------------------------------------------------------------
// Execute preconditions.
// ---------------------------------------------------------------------------

TEST(RenderGraphTest, ExecuteThrowsIfNotCompiled)
{
	RenderGraph g;
	MockPass p("solo", {}, {});
	g.AddPass(&p);

	// Passing a null command buffer is fine here because Execute() throws
	// before any pass is invoked. This is a precondition-check test.
	RenderCache*         nullCache = nullptr;
	const RenderContext* nullCtx   = nullptr;
	GPUProfiler          profiler;      // default (uninitialized) — unused before throw
	FrameProfile         frameProfile;
	EXPECT_THROW(g.Execute(vk::CommandBuffer{}, *nullCache, *nullCtx, profiler, frameProfile),
	             std::runtime_error);
}

// ---------------------------------------------------------------------------
// Topology shape coverage: fan-out, diamond, multi-resource edges.
// ---------------------------------------------------------------------------

namespace {
// Position of a node in the compiled order (or SIZE_MAX if absent).
size_t OrderIndex(const RenderGraph& g, const RenderGraph::NodeT* node)
{
	const auto& order = g.CompiledOrder();
	for (size_t i = 0; i < order.size(); ++i)
		if (order[i] == node) return i;
	return SIZE_MAX;
}
} // anonymous namespace

TEST(RenderGraphTest, DiamondDependency)
{
	// A → B, A → C, B → D, C → D.
	MockPass a("A", {},                          {AttachmentName::Position});
	MockPass b("B", {AttachmentName::Position},  {AttachmentName::Normal});
	MockPass c("C", {AttachmentName::Position},  {AttachmentName::Albedo});
	MockPass d("D", {AttachmentName::Normal, AttachmentName::Albedo}, {});

	RenderGraph g;
	auto* na = g.AddPass(&a);
	auto* nb = g.AddPass(&b);
	auto* nc = g.AddPass(&c);
	auto* nd = g.AddPass(&d);

	ASSERT_TRUE(g.Connect(na, AttachmentName::Position, nb));
	ASSERT_TRUE(g.Connect(na, AttachmentName::Position, nc));
	ASSERT_TRUE(g.Connect(nb, AttachmentName::Normal,   nd));
	ASSERT_TRUE(g.Connect(nc, AttachmentName::Albedo,   nd));

	g.Compile();

	const size_t ia = OrderIndex(g, na), ib = OrderIndex(g, nb),
	             ic = OrderIndex(g, nc), id = OrderIndex(g, nd);
	// A before B and C; B and C before D.
	EXPECT_LT(ia, ib);
	EXPECT_LT(ia, ic);
	EXPECT_LT(ib, id);
	EXPECT_LT(ic, id);
}

TEST(RenderGraphTest, MultipleResourceEdgesBetweenSamePair)
{
	// A writes X and Y; B reads both. Two distinct edges, one per resource.
	MockPass a("A", {}, {AttachmentName::Position, AttachmentName::Normal});
	MockPass b("B", {AttachmentName::Position, AttachmentName::Normal}, {});

	RenderGraph g;
	auto* na = g.AddPass(&a);
	auto* nb = g.AddPass(&b);

	ASSERT_TRUE(g.Connect(na, AttachmentName::Position, nb));
	ASSERT_TRUE(g.Connect(na, AttachmentName::Normal,   nb));
	// Re-connecting an existing edge is rejected.
	EXPECT_FALSE(g.Connect(na, AttachmentName::Position, nb));

	g.Compile();
	EXPECT_LT(OrderIndex(g, na), OrderIndex(g, nb));
}

TEST(RenderGraphTest, RebuildProducesSameOrder)
{
	MockPass a("A", {},                         {AttachmentName::Position});
	MockPass b("B", {AttachmentName::Position}, {AttachmentName::HDRColor});
	MockPass c("C", {AttachmentName::HDRColor}, {});

	auto build = [&](RenderGraph& g) {
		auto* na = g.AddPass(&a);
		auto* nb = g.AddPass(&b);
		auto* nc = g.AddPass(&c);
		g.Connect(na, AttachmentName::Position, nb);
		g.Connect(nb, AttachmentName::HDRColor, nc);
		g.Compile();
	};

	RenderGraph g;
	build(g);
	std::vector<std::string> first;
	for (auto* n : g.CompiledOrder()) first.push_back(n->name);

	g.Reset();
	EXPECT_EQ(g.PassCount(), 3u);
	EXPECT_TRUE(g.CompiledOrder().empty());
	g.Clear();
	EXPECT_EQ(g.PassCount(), 0u);
	EXPECT_TRUE(g.CompiledOrder().empty());
	build(g);
	std::vector<std::string> second;
	for (auto* n : g.CompiledOrder()) second.push_back(n->name);

	EXPECT_EQ(first, second);
	ASSERT_EQ(first.size(), 3u);
	EXPECT_EQ(first[0], "A");
	EXPECT_EQ(first[1], "B");
	EXPECT_EQ(first[2], "C");
}

TEST(RenderGraphTest, CycleErrorNamesInvolvedNodes)
{
	// Connect keeps the graph acyclic, so to exercise Compile's own cycle
	// guard we force the closing edge raw (bypassing Connect). The thrown
	// message should still name the cyclic passes so a misconfiguration is
	// debuggable without bisecting.
	MockPass a("AlphaPass", {AttachmentName::Position}, {AttachmentName::HDRColor});
	MockPass b("BetaPass",  {AttachmentName::HDRColor}, {AttachmentName::Position});

	RenderGraph g;
	auto* na = g.AddPass(&a);
	auto* nb = g.AddPass(&b);
	ASSERT_TRUE(g.Connect(na, AttachmentName::HDRColor, nb));   // A → B

	EXPECT_FALSE(g.Connect(nb, AttachmentName::Position, na));
	ASSERT_NO_THROW(g.Compile());
	// Force B → A raw: each pass here has exactly one input/output socket.
	ASSERT_EQ(na->inputs.size(), 1u);
	ASSERT_EQ(nb->outputs.size(), 1u);
	nb->outputs[0]->targets.push_back(na->inputs[0].get());
	na->inputs[0]->incoming.from = nb->outputs[0].get();

	try
	{
		g.Compile();
		FAIL() << "expected cycle to throw";
	}
	catch (const std::runtime_error& e)
	{
		const std::string msg = e.what();
		EXPECT_NE(msg.find("AlphaPass"), std::string::npos) << msg;
		EXPECT_NE(msg.find("BetaPass"),  std::string::npos) << msg;
	}
}

// ---------------------------------------------------------------------------
// Pass profiling counters - passes report draw/dispatch counts by returning a
// PassStats from Record() so RenderContext stays an immutable snapshot; the
// RenderGraph aggregates them per pass while profiling (see RenderGraph::Execute).
// ---------------------------------------------------------------------------

class PassCountersTest : public VulkanTestShared
{
protected:
	// VulkanTestShared provides SetUp/TearDown (device, command pool).
};

TEST_F(PassCountersTest, RecordReturnsStats)
{
	if (!m_hasVulkan) GTEST_SKIP() << "No Vulkan-capable GPU found.";

	CounterPass pass("A", {}, {AttachmentName::Position});

	RenderCache cache(*m_device, PhysicalDevice());
	RenderContext ctx;
	ctx.frameIndex = 0;

	// CounterPass reports two draws + one dispatch per Record().
	const PassStats stats = pass.Record(vk::CommandBuffer{}, cache, ctx);
	EXPECT_EQ(stats.drawCalls, 2u);
	EXPECT_EQ(stats.dispatches, 1u);

	// Record() is stateless: a second call returns the same stats, not an
	// accumulation.
	const PassStats stats2 = pass.Record(vk::CommandBuffer{}, cache, ctx);
	EXPECT_EQ(stats2.drawCalls, 2u);
	EXPECT_EQ(stats2.dispatches, 1u);
}

TEST_F(PassCountersTest, ExecuteRequiresNeuralServicesForNeuralPass)
{
	if (!m_hasVulkan) GTEST_SKIP() << "No Vulkan-capable GPU found.";

	render::UploadShaderRequest request;
	request.shaderId = 1;
	request.version = 1;
	request.primaryType = ShaderType::NEURAL;
	render::ShaderStageUpload stage;
	stage.code = "def run(context):\n    return context\n";
	request.stages.emplace(ShaderType::NEURAL, std::move(stage));
	auto shader = std::make_shared<ShaderGPU>(*m_device, request);

	NeuralPass pass(shader);
	CPUPorts ports;
	ports.kind = "NeuralPass";
	ports.ports = {
		{"image", PortDirection::Input, "sampler2D", 0, 0},
		{"outputImage", PortDirection::Output, "image2D", 1, 0},
	};
	RenderGraph graph;
	auto* node = graph.AddPass(&pass, ports, {"image"});
	ASSERT_NE(node, nullptr);
	graph.Compile();

	RenderCache cache(*m_device, PhysicalDevice());
	RenderContext ctx;
	GPUProfiler profiler;
	FrameProfile profile;
	try
	{
		graph.Execute(vk::CommandBuffer{}, cache, ctx, profiler, profile);
		FAIL() << "expected a NeuralPass without neural execution services to throw";
	}
	catch (const std::runtime_error& error)
	{
		const std::string message = error.what();
		EXPECT_NE(message.find("NeuralPass requires neural execution services"),
		          std::string::npos) << message;
	}
}

class RenderGraphParallelTest : public VulkanTestShared
{
protected:
	// VulkanTestShared provides SetUp/TearDown (device, queue).
};

TEST_F(RenderGraphParallelTest, IndependentPassesSubmitWithCompletionWaits)
{
	if (!m_hasVulkan) GTEST_SKIP() << "No Vulkan-capable GPU found.";

	CounterPass a("A", {}, {AttachmentName::Position});
	CounterPass b("B", {AttachmentName::Position}, {AttachmentName::Normal});
	CounterPass c("C", {}, {AttachmentName::HDRColor});

	RenderGraph graph;
	auto* na = graph.AddPass(&a);
	auto* nb = graph.AddPass(&b);
	auto* nc = graph.AddPass(&c);
	ASSERT_TRUE(graph.Connect(na, AttachmentName::Position, nb));
	ASSERT_NE(nc, nullptr);
	graph.Compile();

	RenderCache cache(*m_device, PhysicalDevice());
	RenderContext ctx;
	GPUProfiler profiler;
	FrameProfile profile;
	const RenderGraph::ParallelExecution parallel{
		&*m_device, m_queue.get(), m_graphicsQueueFamily, nullptr};
	const RenderGraph::ExecutionResult result =
		graph.Execute(vk::CommandBuffer{}, cache, ctx, profiler, profile, nullptr, &parallel);

	const auto& order = graph.CompiledOrder();
	ASSERT_EQ(order.size(), 3u);
	ASSERT_EQ(profile.passes.size(), order.size());
	EXPECT_EQ(static_cast<size_t>(profile.passCount), order.size());
	uint32_t totalDraws = 0;
	uint32_t totalDispatches = 0;
	for (size_t i = 0; i < order.size(); ++i)
	{
		ASSERT_NE(order[i]->data.Pass(), nullptr);
		EXPECT_EQ(profile.passes[i].name, order[i]->data.Pass()->io.name);
		EXPECT_EQ(profile.passes[i].drawCalls, 2u);
		EXPECT_EQ(profile.passes[i].dispatches, 1u);
		EXPECT_DOUBLE_EQ(profile.passes[i].gpuMs, 0.0);
		totalDraws += profile.passes[i].drawCalls;
		totalDispatches += profile.passes[i].dispatches;
	}
	EXPECT_EQ(profile.drawCalls, totalDraws);
	EXPECT_EQ(profile.dispatches, totalDispatches);
	EXPECT_GT(profile.cpuRecordMs, 0.0);

	ASSERT_EQ(result.waits.size(), 3u);
	std::vector<vk::Semaphore> semaphores;
	std::vector<uint64_t> values;
	semaphores.reserve(result.waits.size());
	values.reserve(result.waits.size());
	for (const RenderGraph::CompletionWait& wait : result.waits)
	{
		EXPECT_TRUE(static_cast<bool>(wait.semaphore));
		EXPECT_GT(wait.value, 0u);
		semaphores.push_back(wait.semaphore);
		values.push_back(wait.value);
	}
	const vk::SemaphoreWaitInfo waitInfo(
		{}, static_cast<uint32_t>(semaphores.size()), semaphores.data(), values.data());
	EXPECT_EQ(m_device->waitSemaphores(waitInfo, 5'000'000'000), vk::Result::eSuccess);
}

// ---------------------------------------------------------------------------
// Port-based sockets (Stage 1)
// ---------------------------------------------------------------------------

namespace {

CPUPorts MakePorts(std::vector<CPUPort> ports)
{
	CPUPorts result;
	result.kind  = "PortPass";
	result.ports = std::move(ports);
	return result;
}

} // anonymous namespace

TEST(RenderGraphTest, AddPassDeclaresPortSockets)
{
	MockPass pass("PortPass", {}, {});
	RenderGraph g;

	const CPUPorts ports = MakePorts({
		{"gWorld", PortDirection::Input, "sampler2D", 0, 0},
		{"gOut",   PortDirection::Output, "image2D", 1, 0},
	});
	auto* node = g.AddPass(&pass, ports);

	ASSERT_NE(node, nullptr);
	ASSERT_EQ(node->inputs.size(), 1u);
	ASSERT_EQ(node->outputs.size(), 1u);
	EXPECT_EQ(node->inputs[0]->name, "gWorld");
	EXPECT_EQ(node->outputs[0]->name, "gOut");
	EXPECT_EQ(node->inputs[0]->data.binding, 0u);
	EXPECT_EQ(node->outputs[0]->data.binding, 1u);
}

TEST(RenderGraphTest, ConnectByPortName)
{
	MockPass producer("Producer", {}, {});
	MockPass consumer("Consumer", {}, {});
	RenderGraph g;

	auto* pn = g.AddPass(&producer, MakePorts({
		{"gWorld", PortDirection::Output, "image2D", 0, 0},
	}));
	auto* cn = g.AddPass(&consumer, MakePorts({
		{"gWorld", PortDirection::Input, "sampler2D", 0, 0},
	}));

	EXPECT_TRUE(g.Connect(pn, "gWorld", cn, "gWorld"));
	EXPECT_FALSE(g.Connect(pn, "nope", cn, "gWorld"));
	EXPECT_FALSE(g.Connect(pn, "gWorld", cn, "nope"));

	g.Compile();
	ASSERT_EQ(g.CompiledOrder().size(), 2u);
	EXPECT_EQ(g.CompiledOrder()[0], pn);
	EXPECT_EQ(g.CompiledOrder()[1], cn);
}

TEST(RenderGraphTest, CompileRejectsUnconnectedInput)
{
	MockPass consumer("Consumer", {}, {});
	RenderGraph g;

	auto* cn = g.AddPass(&consumer, MakePorts({
		{"gWorld", PortDirection::Input, "sampler2D", 0, 0},
	}));
	ASSERT_NE(cn, nullptr);

	try
	{
		g.Compile();
		FAIL() << "expected an unconnected-input exception";
	}
	catch (const std::runtime_error& error)
	{
		const std::string message = error.what();
		EXPECT_NE(message.find("Consumer"), std::string::npos);
		EXPECT_NE(message.find("gWorld"), std::string::npos);
	}
}

TEST(RenderGraphTest, CompileAllowsDeclaredExternalInput)
{
	MockPass consumer("Consumer", {}, {});
	RenderGraph g;

	auto* cn = g.AddPass(&consumer,
	                      MakePorts({
	                          {"gWorld", PortDirection::Input, "sampler2D", 0, 0},
	                      }),
	                      {"gWorld"});
	ASSERT_NE(cn, nullptr);

	EXPECT_NO_THROW(g.Compile());
	EXPECT_EQ(g.CompiledOrder().size(), 1u);
}
