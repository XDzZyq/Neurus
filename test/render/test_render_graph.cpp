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

#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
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

std::shared_ptr<ShaderGPU> MakeNeuralTestShader(const vk::raii::Device& device)
{
	render::UploadShaderRequest request;
	request.shaderId = 1;
	request.version = 1;
	request.primaryType = ShaderType::NEURAL;
	render::ShaderStageUpload stage;
	stage.code = "def run(context):\n    return context\n";
	request.stages.emplace(ShaderType::NEURAL, std::move(stage));
	return std::make_shared<ShaderGPU>(device, request);
}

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

// ---------------------------------------------------------------------------
// Compiled execution plan and graph-owned barrier execution.
// ---------------------------------------------------------------------------

namespace {

class LegacyOverlayPass : public Pass
{
public:
	PassIO GetIO() const override
	{
		PassIO io;
		io.name = "LegacyOverlayPass";
		io.reads = {{AttachmentName::ComposedOutput, 0}};
		io.writes = {{AttachmentName::OverlayOutput, 1}};
		return io;
	}

	void CollectGraphAccesses(const PassFrame& frame,
	                          std::vector<GraphImageAccess>& images,
	                          std::vector<GraphBufferAccess>&) const override
	{
		const vk::Extent2D extent{frame.ctx.width, frame.ctx.height};
		const vk::ClearColorValue black(std::array<float, 4>{0.0f, 0.0f, 0.0f, 0.0f});

		GraphImageAccess sourceAccess;
		sourceAccess.image = &frame.cache.GetAttachment(AttachmentName::ComposedOutput, extent);
		sourceAccess.usage = GraphImageUsage::SampledRead;
		sourceAccess.phase = GraphAccessPhase::Pass;
		sourceAccess.timing = GraphAccessTiming::Before;
		sourceAccess.clearWhenUndefined = black;
		images.push_back(sourceAccess);

		GraphImageAccess outputAccess;
		outputAccess.image = &frame.cache.GetAttachment(AttachmentName::OverlayOutput, extent);
		outputAccess.usage = GraphImageUsage::StorageWrite;
		outputAccess.phase = GraphAccessPhase::Pass;
		outputAccess.timing = GraphAccessTiming::Before;
		images.push_back(outputAccess);
	}

	PassStats Record(vk::CommandBuffer, RenderCache&, const RenderContext&) override
	{
		m_records.fetch_add(1);
		return {};
	}

	std::atomic<int> m_records{0};
};

class PortPass : public Pass
{
public:
	explicit PortPass(std::string name) : m_name(std::move(name)) {}

	PassIO GetIO() const override
	{
		PassIO io;
		io.name = m_name;
		return io;
	}

	PassStats Record(vk::CommandBuffer, const PassFrame&) override
	{
		m_records.fetch_add(1);
		return {};
	}

	std::vector<GraphPortAccessOverride> GraphPortAccessOverrides() const override
	{
		return m_overrides;
	}

	std::vector<GraphPortAccessOverride> m_overrides;
	std::atomic<int> m_records{0};

private:
	std::string m_name;
};

GraphOutputTag StorageTag()
{
	return GraphOutputTag{GraphFormat::Rgba16f, GraphUsage::StorageSampled};
}

bool HasPred(const std::vector<size_t>& preds, const size_t value)
{
	for (const size_t pred : preds)
		if (pred == value)
			return true;
	return false;
}

size_t PlanIndex(const RenderExecutionPlan& plan, const std::string_view nodeId)
{
	const auto& nodes = plan.Nodes();
	for (size_t i = 0; i < nodes.size(); ++i)
		if (nodes[i].nodeId == nodeId)
			return i;
	return static_cast<size_t>(-1);
}

} // anonymous namespace

class RenderGraphExecutionPlanTest : public VulkanTestShared
{
};

class RenderGraphBarrierExecutionTest : public VulkanTestShared
{
};

TEST_F(RenderGraphExecutionPlanTest, CompileCachesStaticPortAccesses)
{
	PortPass writer("WriterPass");
	PortPass reader("ReaderPass");
	PortPass third("ThirdWriter");
	RenderGraph graph;

	auto* writeNode = graph.AddPass(&writer, MakePorts({
		{"outputImage", PortDirection::Output, "image2D", 1, 0, StorageTag()},
	}), {}, "write");
	auto* readNode = graph.AddPass(&reader, MakePorts({
		{"inputImage", PortDirection::Input, "sampler2D", 0, 0},
	}), {}, "read");
	auto* thirdNode = graph.AddPass(&third, MakePorts({
		{"outputImage", PortDirection::Output, "image2D", 1, 0, StorageTag()},
	}), {}, "third");
	ASSERT_TRUE(graph.Connect(writeNode, "outputImage", readNode, "inputImage"));

	graph.Compile();
	const RenderExecutionPlan& plan = graph.ExecutionPlan();
	ASSERT_FALSE(plan.Empty());
	ASSERT_EQ(plan.NodeCount(), 3u);

	const RenderPlanNode* writeEntry = plan.FindNode("write");
	ASSERT_NE(writeEntry, nullptr);
	ASSERT_EQ(writeEntry->images.size(), 1u);
	EXPECT_EQ(writeEntry->images[0].resourceKey, "write/outputImage");
	EXPECT_EQ(writeEntry->images[0].usage, GraphImageUsage::StorageWrite);
	EXPECT_TRUE(writeEntry->images[0].ownOutput);

	const RenderPlanNode* readEntry = plan.FindNode("read");
	ASSERT_NE(readEntry, nullptr);
	ASSERT_EQ(readEntry->images.size(), 1u);
	EXPECT_EQ(readEntry->images[0].resourceKey, "write/outputImage");
	EXPECT_EQ(readEntry->images[0].resourcePort, "outputImage");
	EXPECT_EQ(readEntry->images[0].usage, GraphImageUsage::SampledRead);
	EXPECT_EQ(readEntry->images[0].phase, GraphAccessPhase::Pass);
	EXPECT_TRUE(readEntry->images[0].dataKind.empty());
	EXPECT_FALSE(readEntry->images[0].ownOutput);

	ASSERT_TRUE(graph.Connect(thirdNode, "outputImage", readNode, "inputImage"));
	EXPECT_TRUE(graph.ExecutionPlan().Empty());

	graph.Compile();
	EXPECT_FALSE(graph.ExecutionPlan().Empty());
	graph.Reset();
	EXPECT_TRUE(graph.ExecutionPlan().Empty());

	graph.Compile();
	EXPECT_FALSE(graph.ExecutionPlan().Empty());
	RenderGraph::GraphT empty;
	graph.Adopt(std::move(empty));
	EXPECT_TRUE(graph.ExecutionPlan().Empty());
}

TEST_F(RenderGraphExecutionPlanTest, CompileAppliesOverridesAndGroupsByPhase)
{
	PortPass consumer("ConsumerPass");
	consumer.m_overrides = {
		{"inputTexture", GraphImageUsage::SampledRead, GraphAccessPhase::NeuralWrite},
		{"outputImage", GraphImageUsage::StorageWrite, GraphAccessPhase::NeuralRead},
	};
	RenderGraph graph;
	auto* environment = graph.AddDataSource("Environment", "environment");
	auto* node = graph.AddPass(&consumer, MakePorts({
		{"inputTexture", PortDirection::Input, "samplerCube", 0, 0},
		{"outputImage", PortDirection::Output, "image2D", 1, 0, StorageTag()},
	}), {}, "consumer");
	ASSERT_TRUE(graph.Connect(environment, "irradiance", node, "inputTexture"));

	graph.Compile();
	const RenderPlanNode* entry = graph.ExecutionPlan().FindNode("consumer");
	ASSERT_NE(entry, nullptr);
	ASSERT_EQ(entry->overrides.size(), 2u);
	ASSERT_EQ(entry->images.size(), 2u);
	EXPECT_EQ(entry->images[0].resourceKey, "consumer/outputImage");
	EXPECT_EQ(entry->images[0].phase, GraphAccessPhase::NeuralRead);
	EXPECT_EQ(entry->images[1].resourceKey, "environment/irradiance");
	EXPECT_EQ(entry->images[1].phase, GraphAccessPhase::NeuralWrite);
	EXPECT_EQ(entry->images[1].dataKind, "Environment");
}

TEST_F(RenderGraphExecutionPlanTest, DataNodeBufferOutputsFeedStaticAccesses)
{
	PortPass consumer("ConsumerPass");
	RenderGraph graph;
	auto* lightingData = graph.AddDataSource("LightingData", "lighting_data");
	auto* node = graph.AddPass(&consumer, MakePorts({
		{"LightBuffer", PortDirection::Input, "StorageBuffer", 5, 0, std::nullopt, true},
	}), {}, "probe");
	ASSERT_TRUE(graph.Connect(lightingData, "pointLights", node, "LightBuffer"));
	graph.Compile();

	const RenderPlanNode* entry = graph.ExecutionPlan().FindNode("probe");
	ASSERT_NE(entry, nullptr);
	EXPECT_TRUE(entry->images.empty());
	ASSERT_EQ(entry->buffers.size(), 1u);
	EXPECT_EQ(entry->buffers[0].resourceKey, "lighting_data/pointLights");
	EXPECT_EQ(entry->buffers[0].resourcePort, "pointLights");
	EXPECT_EQ(entry->buffers[0].dataKind, "LightingData");
	EXPECT_EQ(entry->buffers[0].usage, GraphBufferUsage::ShaderRead);
	EXPECT_TRUE(entry->buffers[0].optional);
}

TEST_F(RenderGraphExecutionPlanTest, DataNodeOutputsFeedStaticAccesses)
{
	if (!HasVulkan())
		GTEST_SKIP() << "No Vulkan-capable GPU found.";

	PortPass consumer("ConsumerPass");
	RenderGraph graph;
	auto* environment = graph.AddDataSource("Environment", "environment");
	auto* node = graph.AddPass(&consumer, MakePorts({
		{"U_Irradiance", PortDirection::Input, "samplerCube", 0, 0},
		{"U_Prefiltered", PortDirection::Input, "samplerCube", 1, 0},
	}), {}, "probe");
	ASSERT_TRUE(graph.Connect(environment, "irradiance", node, "U_Irradiance"));
	ASSERT_TRUE(graph.Connect(environment, "prefiltered", node, "U_Prefiltered"));
	graph.Compile();

	const RenderPlanNode* entry = graph.ExecutionPlan().FindNode("probe");
	ASSERT_NE(entry, nullptr);
	ASSERT_EQ(entry->images.size(), 2u);
	EXPECT_EQ(entry->images[0].resourceKey, "environment/irradiance");
	EXPECT_EQ(entry->images[0].resourcePort, "irradiance");
	EXPECT_EQ(entry->images[0].dataKind, "Environment");
	EXPECT_EQ(entry->images[0].usage, GraphImageUsage::SampledRead);
	EXPECT_EQ(entry->images[1].resourceKey, "environment/prefiltered");
	EXPECT_FALSE(entry->images[0].ownOutput);

	RenderCache cache(*m_device, PhysicalDevice());
	RenderContext ctx;
	ctx.width = 32;
	ctx.height = 32;
	ctx.frameIndex = 0;
	Image* fallback = cache.GetFallbackEnvironmentCube().GetImage();
	ASSERT_NE(fallback, nullptr);
	ASSERT_EQ(fallback->State(), ImageState::Undefined);

	GPUProfiler profiler;
	FrameProfile profile;
	auto& cmd = BeginCmd();
	graph.Execute(*cmd, cache, ctx, profiler, profile);
	EndSubmitWait(cmd);

	EXPECT_EQ(fallback->State(), ImageState::ColorShaderRead);
	EXPECT_EQ(consumer.m_records.load(), 1);
}

TEST_F(RenderGraphBarrierExecutionTest, LegacyOverlayNodePlansDynamicAccessesAndClear)
{
	if (!HasVulkan())
		GTEST_SKIP() << "No Vulkan-capable GPU found.";

	LegacyOverlayPass pass;
	RenderGraph graph;
	auto* node = graph.AddPass(&pass);
	ASSERT_NE(node, nullptr);
	ASSERT_TRUE(node->data.Pass()->legacyExternal);
	graph.Compile();

	RenderCache cache(*m_device, PhysicalDevice());
	RenderContext ctx;
	ctx.width = 16;
	ctx.height = 16;
	ctx.frameIndex = 0;
	GPUProfiler profiler;
	FrameProfile profile;
	auto& cmd = BeginCmd();
	graph.Execute(*cmd, cache, ctx, profiler, profile);
	EndSubmitWait(cmd);

	auto& source = cache.GetAttachment(AttachmentName::ComposedOutput, {16, 16});
	auto& output = cache.GetAttachment(AttachmentName::OverlayOutput, {16, 16});
	EXPECT_EQ(source.State(), ImageState::ColorShaderRead);
	EXPECT_EQ(output.State(), ImageState::ShaderWrite);
	EXPECT_EQ(pass.m_records.load(), 1);

	const GraphBarrierPlan& plan = graph.LastBarrierPlan();
	ASSERT_EQ(plan.nodes.size(), 1u);
	ASSERT_EQ(plan.nodes[0].passBefore.images.size(), 3u);
	EXPECT_EQ(plan.nodes[0].passBefore.images[0].before, ImageState::Undefined);
	EXPECT_EQ(plan.nodes[0].passBefore.images[0].after, ImageState::TransferDst);
	EXPECT_TRUE(plan.nodes[0].passBefore.images[0].clearAfter.has_value());
	EXPECT_EQ(plan.nodes[0].passBefore.images[1].before, ImageState::TransferDst);
	EXPECT_EQ(plan.nodes[0].passBefore.images[1].after, ImageState::ColorShaderRead);
	EXPECT_EQ(plan.nodes[0].passBefore.images[2].before, ImageState::Undefined);
	EXPECT_EQ(plan.nodes[0].passBefore.images[2].after, ImageState::ShaderWrite);
}

TEST_F(RenderGraphBarrierExecutionTest, SequentialExecutionEmitsGraphBarriersAndCommitsState)
{
	if (!HasVulkan())
		GTEST_SKIP() << "No Vulkan-capable GPU found.";

	PortPass writer("WriterPass");
	PortPass reader("ReaderPass");
	RenderGraph graph;
	auto* writeNode = graph.AddPass(&writer, MakePorts({
		{"outputImage", PortDirection::Output, "image2D", 1, 0, StorageTag()},
	}), {}, "writer");
	auto* readNode = graph.AddPass(&reader, MakePorts({
		{"inputImage", PortDirection::Input, "sampler2D", 0, 0},
	}), {}, "reader");
	ASSERT_TRUE(graph.Connect(writeNode, "outputImage", readNode, "inputImage"));
	graph.Compile();

	RenderCache cache(*m_device, PhysicalDevice());
	cache.PlanResource("writer/outputImage", StorageTag());
	RenderContext ctx;
	ctx.width = 32;
	ctx.height = 32;
	ctx.frameIndex = 0;
	GPUProfiler profiler;
	FrameProfile profile;
	auto& cmd = BeginCmd();
	graph.Execute(*cmd, cache, ctx, profiler, profile);
	EndSubmitWait(cmd);

	Image& image = cache.GetResource("writer/outputImage", {32, 32});
	EXPECT_EQ(image.State(), ImageState::ColorShaderRead);
	EXPECT_EQ(writer.m_records.load(), 1);
	EXPECT_EQ(reader.m_records.load(), 1);

	const RenderExecutionPlan& execution = graph.ExecutionPlan();
	const size_t writerIndex = PlanIndex(execution, "writer");
	const size_t readerIndex = PlanIndex(execution, "reader");
	ASSERT_LT(writerIndex, readerIndex);
	const GraphBarrierPlan& plan = graph.LastBarrierPlan();
	ASSERT_EQ(plan.nodes.size(), 2u);
	ASSERT_EQ(plan.nodes[writerIndex].passBefore.images.size(), 1u);
	EXPECT_EQ(plan.nodes[writerIndex].passBefore.images[0].before, ImageState::Undefined);
	EXPECT_EQ(plan.nodes[writerIndex].passBefore.images[0].after, ImageState::ShaderWrite);
	ASSERT_EQ(plan.nodes[readerIndex].passBefore.images.size(), 1u);
	EXPECT_EQ(plan.nodes[readerIndex].passBefore.images[0].before, ImageState::ShaderWrite);
	EXPECT_EQ(plan.nodes[readerIndex].passBefore.images[0].after, ImageState::ColorShaderRead);
}

TEST_F(RenderGraphBarrierExecutionTest, ParallelReadFanOutSharesTransitionPrelude)
{
	if (!HasVulkan())
		GTEST_SKIP() << "No Vulkan-capable GPU found.";

	PortPass writer("WriterPass");
	PortPass reader1("Reader1Pass");
	PortPass reader2("Reader2Pass");
	PortPass independent("IndependentPass");
	RenderGraph graph;
	auto* writeNode = graph.AddPass(&writer, MakePorts({
		{"outputImage", PortDirection::Output, "image2D", 1, 0, StorageTag()},
	}), {}, "writer");
	auto* reader1Node = graph.AddPass(&reader1, MakePorts({
		{"inputImage", PortDirection::Input, "sampler2D", 0, 0},
	}), {}, "reader1");
	auto* reader2Node = graph.AddPass(&reader2, MakePorts({
		{"inputImage", PortDirection::Input, "sampler2D", 0, 0},
	}), {}, "reader2");
	graph.AddPass(&independent, MakePorts({
		{"outputImage", PortDirection::Output, "image2D", 1, 0, StorageTag()},
	}), {}, "independent");
	ASSERT_TRUE(graph.Connect(writeNode, "outputImage", reader1Node, "inputImage"));
	ASSERT_TRUE(graph.Connect(writeNode, "outputImage", reader2Node, "inputImage"));
	graph.Compile();

	RenderCache cache(*m_device, PhysicalDevice());
	cache.PlanResource("writer/outputImage", StorageTag());
	cache.PlanResource("independent/outputImage", StorageTag());
	RenderContext ctx;
	ctx.width = 32;
	ctx.height = 32;
	ctx.frameIndex = 0;
	GPUProfiler profiler;
	FrameProfile profile;
	ThreadPool pool(2);
	const RenderGraph::ParallelExecution parallel{
		&*m_device, m_queue.get(), m_graphicsQueueFamily, &pool};
	const RenderGraph::ExecutionResult result =
		graph.Execute(vk::CommandBuffer{}, cache, ctx, profiler, profile, nullptr, &parallel);

	ASSERT_EQ(result.waits.size(), 4u);
	std::vector<vk::Semaphore> semaphores;
	std::vector<uint64_t> values;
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

	Image& image = cache.GetResource("writer/outputImage", {32, 32});
	EXPECT_EQ(image.State(), ImageState::ColorShaderRead);
	EXPECT_EQ(writer.m_records.load(), 1);
	EXPECT_EQ(reader1.m_records.load(), 1);
	EXPECT_EQ(reader2.m_records.load(), 1);
	EXPECT_EQ(independent.m_records.load(), 1);

	const RenderExecutionPlan& execution = graph.ExecutionPlan();
	const size_t writerIndex = PlanIndex(execution, "writer");
	const size_t reader1Index = PlanIndex(execution, "reader1");
	const size_t reader2Index = PlanIndex(execution, "reader2");
	ASSERT_NE(writerIndex, static_cast<size_t>(-1));
	ASSERT_NE(reader1Index, static_cast<size_t>(-1));
	ASSERT_NE(reader2Index, static_cast<size_t>(-1));
	const GraphBarrierPlan& plan = graph.LastBarrierPlan();
	ASSERT_EQ(plan.nodes.size(), 4u);

	const bool reader1OwnsTransition =
		!plan.nodes[reader1Index].passBefore.images.empty();
	const bool reader2OwnsTransition =
		!plan.nodes[reader2Index].passBefore.images.empty();
	EXPECT_NE(reader1OwnsTransition, reader2OwnsTransition)
		<< "exactly one reader emits the shared transition";
	const size_t ownerIndex = reader1OwnsTransition ? reader1Index : reader2Index;
	const size_t fanoutIndex = reader1OwnsTransition ? reader2Index : reader1Index;
	EXPECT_TRUE(plan.nodes[fanoutIndex].passBefore.images.empty());
	EXPECT_TRUE(HasPred(plan.nodes[fanoutIndex].barrierPredecessors, ownerIndex));
	EXPECT_FALSE(HasPred(plan.nodes[fanoutIndex].workPredecessors, ownerIndex));
	EXPECT_FALSE(HasPred(plan.nodes[reader1Index].workPredecessors, reader2Index));
	EXPECT_FALSE(HasPred(plan.nodes[reader2Index].workPredecessors, reader1Index));
	EXPECT_TRUE(HasPred(plan.nodes[fanoutIndex].workPredecessors, writerIndex));
}

// ---------------------------------------------------------------------------
// NeuralPass split-phase accesses and multi-frame graph execution.
// ---------------------------------------------------------------------------

namespace {

void BuildNeuralGraph(RenderGraph& graph,
                      PortPass& producer,
                      NeuralPass& neural,
                      PortPass& consumer,
                      RenderCache& cache)
{
	CPUPorts producerPorts;
	producerPorts.kind = "ProducerPass";
	producerPorts.ports = {
		{"outputImage", PortDirection::Output, "image2D", 1, 0, StorageTag()},
	};
	CPUPorts neuralPorts;
	neuralPorts.kind = "NeuralPass";
	neuralPorts.ports = {
		{"image", PortDirection::Input, "sampler2D", 0, 0},
		{"outputImage", PortDirection::Output, "image2D", 1, 0, StorageTag()},
	};
	CPUPorts consumerPorts;
	consumerPorts.kind = "ConsumerPass";
	consumerPorts.ports = {
		{"inputImage", PortDirection::Input, "sampler2D", 0, 0},
	};

	auto* producerNode = graph.AddPass(&producer, producerPorts, {}, "producer");
	auto* neuralNode = graph.AddPass(&neural, neuralPorts, {}, "neural");
	auto* consumerNode = graph.AddPass(&consumer, consumerPorts, {}, "consumer");
	ASSERT_NE(producerNode, nullptr);
	ASSERT_NE(neuralNode, nullptr);
	ASSERT_NE(consumerNode, nullptr);
	ASSERT_TRUE(graph.Connect(producerNode, "outputImage", neuralNode, "image"));
	ASSERT_TRUE(graph.Connect(neuralNode, "outputImage", consumerNode, "inputImage"));
	graph.Compile();
	cache.PlanResource("producer/outputImage", StorageTag());
	cache.PlanResource("neural/outputImage", StorageTag());
}

RenderGraph::NeuralExecution MakeCpuNeuralExecution(
	const vk::raii::Device& device,
	SharedQueue& queue,
	const render::NeuralPassExecutor& executor)
{
	RenderGraph::NeuralExecution neural;
	neural.device = &device;
	neural.queue = &queue;
	neural.timeoutNs = 5'000'000'000;
	neural.executor = &executor;
	neural.preference = bridge::BackendPreference::Automatic;
	neural.selection = bridge::BackendSelection{bridge::Backend::CPU, 0, {}};
	return neural;
}

} // anonymous namespace

class NeuralPassAccessTest : public VulkanTestShared
{
protected:
	void ClearToColor(Image& image)
	{
		auto& cmd = BeginCmd();
		Barrier::Transition(*cmd, image, ImageState::TransferDst);
		const vk::ClearColorValue color(std::array<float, 4>{0.25f, 0.5f, 0.75f, 1.0f});
		cmd.clearColorImage(*image.ImageHandle(), vk::ImageLayout::eTransferDstOptimal,
		                    color, image.AllSubresources());
		EndSubmitWait(cmd);
	}

	void WaitForCompletion(const RenderGraph::ExecutionResult& result)
	{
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
		ASSERT_EQ(semaphores.size(), 3u);
		const vk::SemaphoreWaitInfo waitInfo(
			{}, static_cast<uint32_t>(semaphores.size()), semaphores.data(), values.data());
		ASSERT_EQ(m_device->waitSemaphores(waitInfo, 5'000'000'000), vk::Result::eSuccess);
	}
};

TEST_F(NeuralPassAccessTest, DeclaresSplitPhaseHostBufferAccesses)
{
	if (!m_hasVulkan)
		GTEST_SKIP() << "No Vulkan-capable GPU found.";

	NeuralPass pass(MakeNeuralTestShader(*m_device));
	pass.UseExternalMemory(false);

	RenderCache cache(*m_device, PhysicalDevice());
	RenderContext ctx;
	ctx.width = 8;
	ctx.height = 8;
	ctx.frameIndex = 0;
	Image& input = cache.GetAttachment(AttachmentName::HDRColor, {8, 8});
	Image& output = cache.GetAttachment(AttachmentName::ComposedOutput, {8, 8});

	PassResources resources;
	resources.SetInput("image", &input);
	resources.SetOutput("outputImage", &output);
	PassFrame frame{cache, ctx, std::move(resources), 0};
	pass.PrepareGraphFrame(frame);

	const std::vector<GraphPortAccessOverride> overrides = pass.GraphPortAccessOverrides();
	ASSERT_EQ(overrides.size(), 2u);
	EXPECT_EQ(overrides[0].port, "image");
	EXPECT_EQ(overrides[0].usage, GraphImageUsage::TransferRead);
	EXPECT_EQ(overrides[0].phase, GraphAccessPhase::NeuralRead);
	EXPECT_EQ(overrides[1].port, "outputImage");
	EXPECT_EQ(overrides[1].usage, GraphImageUsage::TransferWrite);
	EXPECT_EQ(overrides[1].phase, GraphAccessPhase::NeuralWrite);

	std::vector<GraphImageAccess> images;
	AppendPortImageAccess("image", PortDirection::Input, "sampler2D",
	                      frame.resources.Input("image"), overrides,
	                      GraphAccessPhase::Pass, images);
	AppendPortImageAccess("outputImage", PortDirection::Output, "image2D",
	                      frame.resources.Output("outputImage"), overrides,
	                      GraphAccessPhase::Pass, images);

	std::vector<GraphBufferAccess> buffers;
	pass.CollectGraphAccesses(frame, images, buffers);

	ASSERT_EQ(images.size(), 2u);
	EXPECT_EQ(images[0].image, &input);
	EXPECT_EQ(images[0].usage, GraphImageUsage::TransferRead);
	EXPECT_EQ(images[0].phase, GraphAccessPhase::NeuralRead);
	EXPECT_EQ(images[0].timing, GraphAccessTiming::Before);
	EXPECT_EQ(images[1].image, &output);
	EXPECT_EQ(images[1].usage, GraphImageUsage::TransferWrite);
	EXPECT_EQ(images[1].phase, GraphAccessPhase::NeuralWrite);
	EXPECT_EQ(images[1].timing, GraphAccessTiming::Before);

	const RenderCache::ExternalBufferLease inputLease =
		cache.FindExternalBuffer("NeuralPass::Input");
	const RenderCache::ExternalBufferLease outputLease =
		cache.FindExternalBuffer("NeuralPass::Output");
	ASSERT_TRUE(static_cast<bool>(inputLease));
	ASSERT_TRUE(static_cast<bool>(outputLease));
	EXPECT_TRUE(inputLease.hostVisible);
	EXPECT_TRUE(outputLease.hostVisible);
	EXPECT_EQ(inputLease.view.kind, bridge::ExternalMemoryKind::HostPointer);
	EXPECT_EQ(outputLease.view.kind, bridge::ExternalMemoryKind::HostPointer);

	ASSERT_EQ(buffers.size(), 4u);
	EXPECT_EQ(buffers[0].buffer, inputLease.buffer);
	EXPECT_EQ(buffers[0].usage, GraphBufferUsage::TransferWrite);
	EXPECT_EQ(buffers[0].phase, GraphAccessPhase::NeuralRead);
	EXPECT_EQ(buffers[0].timing, GraphAccessTiming::Before);
	EXPECT_EQ(buffers[1].buffer, inputLease.buffer);
	EXPECT_EQ(buffers[1].usage, GraphBufferUsage::HostRead);
	EXPECT_EQ(buffers[1].phase, GraphAccessPhase::NeuralRead);
	EXPECT_EQ(buffers[1].timing, GraphAccessTiming::After);
	EXPECT_EQ(buffers[2].buffer, outputLease.buffer);
	EXPECT_EQ(buffers[2].usage, GraphBufferUsage::HostWrite);
	EXPECT_EQ(buffers[2].phase, GraphAccessPhase::NeuralWrite);
	EXPECT_EQ(buffers[2].timing, GraphAccessTiming::Before);
	EXPECT_EQ(buffers[3].buffer, outputLease.buffer);
	EXPECT_EQ(buffers[3].usage, GraphBufferUsage::TransferRead);
	EXPECT_EQ(buffers[3].phase, GraphAccessPhase::NeuralWrite);
	EXPECT_EQ(buffers[3].timing, GraphAccessTiming::Before);
}

TEST_F(NeuralPassAccessTest, MultiFrameSequentialNeuralGraphCommitsPlannedStates)
{
	if (!m_hasVulkan)
		GTEST_SKIP() << "No Vulkan-capable GPU found.";

	const std::shared_ptr<ShaderGPU> shader = MakeNeuralTestShader(*m_device);
	PortPass producer("ProducerPass");
	NeuralPass neural(shader);
	PortPass consumer("ConsumerPass");
	RenderGraph graph;
	RenderCache cache(*m_device, PhysicalDevice());
	BuildNeuralGraph(graph, producer, neural, consumer, cache);

	const vk::Extent2D extent{16, 16};
	Image& source = cache.GetResource("producer/outputImage", extent);
	ClearToColor(source);
	Image& output = cache.GetResource("neural/outputImage", extent);

	RenderContext ctx;
	ctx.width = extent.width;
	ctx.height = extent.height;
	ctx.frameIndex = 0;
	GPUProfiler profiler;
	FrameProfile profile;
	int executorCalls = 0;
	render::NeuralPassExecutor executor;
	executor.run = [&](const render::NeuralImageRequest& request)
	{
		++executorCalls;
		EXPECT_EQ(request.width, extent.width);
		EXPECT_EQ(request.height, extent.height);
		EXPECT_EQ(request.input.kind, bridge::ExternalMemoryKind::HostPointer);
		EXPECT_EQ(request.output.kind, bridge::ExternalMemoryKind::HostPointer);
	};
	const RenderGraph::NeuralExecution neuralExecution =
		MakeCpuNeuralExecution(*m_device, *m_queue, executor);
	const auto executeFrame = [&]()
	{
		auto& cmd = BeginCmd();
		graph.Execute(*cmd, cache, ctx, profiler, profile, &neuralExecution);
		EndSubmitWait(cmd);
	};

	executeFrame();
	EXPECT_EQ(producer.m_records.load(), 1);
	EXPECT_EQ(consumer.m_records.load(), 1);
	EXPECT_EQ(executorCalls, 1);
	EXPECT_EQ(source.State(), ImageState::TransferSrc);
	EXPECT_EQ(output.State(), ImageState::ColorShaderRead);

	const RenderCache::ExternalBufferLease inputLease =
		cache.FindExternalBuffer("NeuralPass::Input");
	const RenderCache::ExternalBufferLease outputLease =
		cache.FindExternalBuffer("NeuralPass::Output");
	ASSERT_TRUE(static_cast<bool>(inputLease));
	ASSERT_TRUE(static_cast<bool>(outputLease));
	EXPECT_EQ(inputLease.buffer->State(), BufferState::HostRead);
	EXPECT_EQ(outputLease.buffer->State(), BufferState::TransferSrc);

	const size_t neuralIndex = PlanIndex(graph.ExecutionPlan(), "neural");
	ASSERT_NE(neuralIndex, static_cast<size_t>(-1));
	{
		const GraphBarrierPlan& plan = graph.LastBarrierPlan();
		ASSERT_EQ(plan.nodes.size(), 3u);
		const GraphNodeBarrierPlan& nodePlan = plan.nodes[neuralIndex];
		ASSERT_EQ(nodePlan.neuralReadBefore.images.size(), 1u);
		EXPECT_EQ(nodePlan.neuralReadBefore.images[0].image, &source);
		EXPECT_EQ(nodePlan.neuralReadBefore.images[0].before, ImageState::ShaderWrite);
		EXPECT_EQ(nodePlan.neuralReadBefore.images[0].after, ImageState::TransferSrc);
		ASSERT_EQ(nodePlan.neuralReadBefore.buffers.size(), 1u);
		EXPECT_EQ(nodePlan.neuralReadBefore.buffers[0].buffer, inputLease.buffer);
		EXPECT_EQ(nodePlan.neuralReadBefore.buffers[0].before, BufferState::HostWrite);
		EXPECT_EQ(nodePlan.neuralReadBefore.buffers[0].after, BufferState::TransferDst);
		ASSERT_EQ(nodePlan.neuralReadAfter.buffers.size(), 1u);
		EXPECT_EQ(nodePlan.neuralReadAfter.buffers[0].buffer, inputLease.buffer);
		EXPECT_EQ(nodePlan.neuralReadAfter.buffers[0].before, BufferState::TransferDst);
		EXPECT_EQ(nodePlan.neuralReadAfter.buffers[0].after, BufferState::HostRead);
		ASSERT_EQ(nodePlan.neuralWriteBefore.images.size(), 1u);
		EXPECT_EQ(nodePlan.neuralWriteBefore.images[0].image, &output);
		EXPECT_EQ(nodePlan.neuralWriteBefore.images[0].before, ImageState::Undefined);
		EXPECT_EQ(nodePlan.neuralWriteBefore.images[0].after, ImageState::TransferDst);
		ASSERT_EQ(nodePlan.neuralWriteBefore.buffers.size(), 1u);
		EXPECT_EQ(nodePlan.neuralWriteBefore.buffers[0].buffer, outputLease.buffer);
		EXPECT_EQ(nodePlan.neuralWriteBefore.buffers[0].before, BufferState::HostWrite);
		EXPECT_EQ(nodePlan.neuralWriteBefore.buffers[0].after, BufferState::TransferSrc);
		EXPECT_TRUE(nodePlan.neuralWriteAfter.images.empty());
		EXPECT_TRUE(nodePlan.neuralWriteAfter.buffers.empty());
	}

	ctx.frameIndex = 1;
	executeFrame();
	EXPECT_EQ(producer.m_records.load(), 2);
	EXPECT_EQ(consumer.m_records.load(), 2);
	EXPECT_EQ(executorCalls, 2);
	EXPECT_EQ(source.State(), ImageState::TransferSrc);
	EXPECT_EQ(output.State(), ImageState::ColorShaderRead);

	const RenderCache::ExternalBufferLease secondOutputLease =
		cache.FindExternalBuffer("NeuralPass::Output");
	ASSERT_TRUE(static_cast<bool>(secondOutputLease));
	EXPECT_EQ(secondOutputLease.buffer, outputLease.buffer);
	EXPECT_EQ(secondOutputLease.generation, outputLease.generation);
	EXPECT_EQ(inputLease.buffer->State(), BufferState::HostRead);
	EXPECT_EQ(secondOutputLease.buffer->State(), BufferState::TransferSrc);

	{
		const GraphBarrierPlan& plan = graph.LastBarrierPlan();
		ASSERT_EQ(plan.nodes.size(), 3u);
		const GraphNodeBarrierPlan& nodePlan = plan.nodes[neuralIndex];
		ASSERT_EQ(nodePlan.neuralReadBefore.images.size(), 1u);
		EXPECT_EQ(nodePlan.neuralReadBefore.images[0].before, ImageState::ShaderWrite);
		EXPECT_EQ(nodePlan.neuralReadBefore.images[0].after, ImageState::TransferSrc);
		ASSERT_EQ(nodePlan.neuralReadBefore.buffers.size(), 1u);
		EXPECT_EQ(nodePlan.neuralReadBefore.buffers[0].before, BufferState::HostRead);
		EXPECT_EQ(nodePlan.neuralReadBefore.buffers[0].after, BufferState::TransferDst);
		ASSERT_EQ(nodePlan.neuralReadAfter.buffers.size(), 1u);
		EXPECT_EQ(nodePlan.neuralReadAfter.buffers[0].before, BufferState::TransferDst);
		EXPECT_EQ(nodePlan.neuralReadAfter.buffers[0].after, BufferState::HostRead);
		ASSERT_EQ(nodePlan.neuralWriteBefore.images.size(), 1u);
		EXPECT_EQ(nodePlan.neuralWriteBefore.images[0].before, ImageState::ColorShaderRead);
		EXPECT_EQ(nodePlan.neuralWriteBefore.images[0].after, ImageState::TransferDst);
		ASSERT_EQ(nodePlan.neuralWriteBefore.buffers.size(), 1u);
		EXPECT_EQ(nodePlan.neuralWriteBefore.buffers[0].before, BufferState::HostWrite);
		EXPECT_EQ(nodePlan.neuralWriteBefore.buffers[0].after, BufferState::TransferSrc);
	}
}

TEST_F(NeuralPassAccessTest, MultiFrameParallelNeuralGraphCommitsPlannedStates)
{
	if (!m_hasVulkan)
		GTEST_SKIP() << "No Vulkan-capable GPU found.";

	const std::shared_ptr<ShaderGPU> shader = MakeNeuralTestShader(*m_device);
	PortPass producer("ProducerPass");
	NeuralPass neural(shader);
	PortPass consumer("ConsumerPass");
	RenderGraph graph;
	RenderCache cache(*m_device, PhysicalDevice());
	BuildNeuralGraph(graph, producer, neural, consumer, cache);

	const vk::Extent2D extent{16, 16};
	Image& source = cache.GetResource("producer/outputImage", extent);
	ClearToColor(source);
	Image& output = cache.GetResource("neural/outputImage", extent);

	RenderContext ctx;
	ctx.width = extent.width;
	ctx.height = extent.height;
	ctx.frameIndex = 0;
	GPUProfiler profiler;
	FrameProfile profile;
	int executorCalls = 0;
	render::NeuralPassExecutor executor;
	executor.run = [&](const render::NeuralImageRequest&)
	{
		++executorCalls;
	};
	const RenderGraph::NeuralExecution neuralExecution =
		MakeCpuNeuralExecution(*m_device, *m_queue, executor);
	ThreadPool pool(2);
	const RenderGraph::ParallelExecution parallel{
		&*m_device, m_queue.get(), m_graphicsQueueFamily, &pool};

	const auto executeFrame = [&]()
	{
		const RenderGraph::ExecutionResult result =
			graph.Execute(vk::CommandBuffer{}, cache, ctx, profiler, profile,
			              &neuralExecution, &parallel);
		WaitForCompletion(result);
	};

	for (int frame = 0; frame < 2; ++frame)
	{
		ctx.frameIndex = static_cast<uint32_t>(frame);
		executeFrame();
		EXPECT_EQ(producer.m_records.load(), frame + 1);
		EXPECT_EQ(consumer.m_records.load(), frame + 1);
		EXPECT_EQ(executorCalls, frame + 1);
		EXPECT_EQ(source.State(), ImageState::TransferSrc);
		EXPECT_EQ(output.State(), ImageState::ColorShaderRead);
	}

	const auto inputLease = cache.FindExternalBuffer("NeuralPass::Input");
	const auto outputLease = cache.FindExternalBuffer("NeuralPass::Output");
	ASSERT_TRUE(static_cast<bool>(inputLease));
	ASSERT_TRUE(static_cast<bool>(outputLease));
	EXPECT_EQ(inputLease.buffer->State(), BufferState::HostRead);
	EXPECT_EQ(outputLease.buffer->State(), BufferState::TransferSrc);

	const size_t neuralIndex = PlanIndex(graph.ExecutionPlan(), "neural");
	ASSERT_NE(neuralIndex, static_cast<size_t>(-1));
	const GraphBarrierPlan& plan = graph.LastBarrierPlan();
	ASSERT_EQ(plan.nodes.size(), 3u);
	const GraphNodeBarrierPlan& nodePlan = plan.nodes[neuralIndex];
	ASSERT_EQ(nodePlan.neuralReadBefore.images.size(), 1u);
	EXPECT_EQ(nodePlan.neuralReadBefore.images[0].before, ImageState::ShaderWrite);
	EXPECT_EQ(nodePlan.neuralReadBefore.images[0].after, ImageState::TransferSrc);
	ASSERT_EQ(nodePlan.neuralReadBefore.buffers.size(), 1u);
	EXPECT_EQ(nodePlan.neuralReadBefore.buffers[0].before, BufferState::HostRead);
	EXPECT_EQ(nodePlan.neuralReadBefore.buffers[0].after, BufferState::TransferDst);
	ASSERT_EQ(nodePlan.neuralReadAfter.buffers.size(), 1u);
	EXPECT_EQ(nodePlan.neuralReadAfter.buffers[0].before, BufferState::TransferDst);
	EXPECT_EQ(nodePlan.neuralReadAfter.buffers[0].after, BufferState::HostRead);
	ASSERT_EQ(nodePlan.neuralWriteBefore.images.size(), 1u);
	EXPECT_EQ(nodePlan.neuralWriteBefore.images[0].before, ImageState::ColorShaderRead);
	EXPECT_EQ(nodePlan.neuralWriteBefore.images[0].after, ImageState::TransferDst);
	ASSERT_EQ(nodePlan.neuralWriteBefore.buffers.size(), 1u);
	EXPECT_EQ(nodePlan.neuralWriteBefore.buffers[0].before, BufferState::HostWrite);
	EXPECT_EQ(nodePlan.neuralWriteBefore.buffers[0].after, BufferState::TransferSrc);
}

TEST_F(NeuralPassAccessTest, CpuExecutorFailurePassThroughCopiesInputAndContinuesFrames)
{
	if (!m_hasVulkan)
		GTEST_SKIP() << "No Vulkan-capable GPU found.";

	const std::shared_ptr<ShaderGPU> shader = MakeNeuralTestShader(*m_device);
	PortPass producer("ProducerPass");
	NeuralPass neural(shader);
	PortPass consumer("ConsumerPass");
	RenderGraph graph;
	RenderCache cache(*m_device, PhysicalDevice());
	BuildNeuralGraph(graph, producer, neural, consumer, cache);

	const vk::Extent2D extent{16, 16};
	Image& source = cache.GetResource("producer/outputImage", extent);
	ClearToColor(source);
	Image& output = cache.GetResource("neural/outputImage", extent);

	RenderContext ctx;
	ctx.width = extent.width;
	ctx.height = extent.height;
	ctx.frameIndex = 0;
	GPUProfiler profiler;
	FrameProfile profile;
	int executorCalls = 0;
	render::NeuralPassExecutor executor;
	executor.run = [&](const render::NeuralImageRequest&)
	{
		++executorCalls;
		throw std::runtime_error("synthetic CPU inference failure");
	};
	const RenderGraph::NeuralExecution neuralExecution =
		MakeCpuNeuralExecution(*m_device, *m_queue, executor);

	for (int frame = 0; frame < 2; ++frame)
	{
		ctx.frameIndex = static_cast<uint32_t>(frame);
		auto& cmd = BeginCmd();
		graph.Execute(*cmd, cache, ctx, profiler, profile, &neuralExecution);
		EndSubmitWait(cmd);

		EXPECT_EQ(producer.m_records.load(), frame + 1);
		EXPECT_EQ(consumer.m_records.load(), frame + 1);
		EXPECT_EQ(executorCalls, frame + 1);
		EXPECT_EQ(source.State(), ImageState::TransferSrc);
		EXPECT_EQ(output.State(), ImageState::ColorShaderRead);

		const auto inputLease = cache.FindExternalBuffer("NeuralPass::Input");
		const auto outputLease = cache.FindExternalBuffer("NeuralPass::Output");
		ASSERT_TRUE(static_cast<bool>(inputLease));
		ASSERT_TRUE(static_cast<bool>(outputLease));
		EXPECT_EQ(inputLease.buffer->State(), BufferState::HostRead);
		EXPECT_EQ(outputLease.buffer->State(), BufferState::TransferSrc);

		const auto* inputBytes = static_cast<const std::uint8_t*>(inputLease.buffer->Map());
		const auto* outputBytes = static_cast<const std::uint8_t*>(outputLease.buffer->Map());
		ASSERT_NE(inputBytes, nullptr);
		ASSERT_NE(outputBytes, nullptr);
		bool anyNonZero = false;
		for (vk::DeviceSize i = 0; i < inputLease.size; ++i)
		{
			if (inputBytes[i] != 0)
			{
				anyNonZero = true;
				break;
			}
		}
		EXPECT_TRUE(anyNonZero);
		EXPECT_EQ(std::memcmp(inputBytes, outputBytes,
		                      static_cast<std::size_t>(inputLease.size)), 0);
		inputLease.buffer->Unmap();
		outputLease.buffer->Unmap();

		if (frame == 1)
		{
			const size_t neuralIndex = PlanIndex(graph.ExecutionPlan(), "neural");
			ASSERT_NE(neuralIndex, static_cast<size_t>(-1));
			const GraphNodeBarrierPlan& nodePlan =
				graph.LastBarrierPlan().nodes[neuralIndex];
			ASSERT_EQ(nodePlan.neuralReadBefore.images.size(), 1u);
			EXPECT_EQ(nodePlan.neuralReadBefore.images[0].before, ImageState::ShaderWrite);
			EXPECT_EQ(nodePlan.neuralReadBefore.images[0].after, ImageState::TransferSrc);
			ASSERT_EQ(nodePlan.neuralReadBefore.buffers.size(), 1u);
			EXPECT_EQ(nodePlan.neuralReadBefore.buffers[0].before, BufferState::HostRead);
			EXPECT_EQ(nodePlan.neuralReadBefore.buffers[0].after, BufferState::TransferDst);
			ASSERT_EQ(nodePlan.neuralReadAfter.buffers.size(), 1u);
			EXPECT_EQ(nodePlan.neuralReadAfter.buffers[0].before, BufferState::TransferDst);
			EXPECT_EQ(nodePlan.neuralReadAfter.buffers[0].after, BufferState::HostRead);
			ASSERT_EQ(nodePlan.neuralWriteBefore.images.size(), 1u);
			EXPECT_EQ(nodePlan.neuralWriteBefore.images[0].before,
			          ImageState::ColorShaderRead);
			EXPECT_EQ(nodePlan.neuralWriteBefore.images[0].after, ImageState::TransferDst);
			ASSERT_EQ(nodePlan.neuralWriteBefore.buffers.size(), 1u);
			EXPECT_EQ(nodePlan.neuralWriteBefore.buffers[0].before, BufferState::HostWrite);
			EXPECT_EQ(nodePlan.neuralWriteBefore.buffers[0].after, BufferState::TransferSrc);
		}
	}
}
