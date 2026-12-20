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

#include "render/DeferredRenderer.hpp"
#include "render/render_graph/RenderGraph.hpp"
#include "render/passes/NeuralPass.hpp"
#include "render/passes/Pass.hpp"
#include "render/resources/ShaderGPU.hpp"
#include "render/resources/LightingCache.hpp"
#include "render/buffers/CPUBuffer.hpp"
#include "render/RenderCache.hpp"
#include "shared/TestVulkanShared.hpp"
#include "asset/data/NeuralManifest.hpp"
#include "neurus_bridge/VulkanInterop.hpp"

#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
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

NeuralPortSpec NeuralImagePort(std::string name, const GraphFormat format, const GraphUsage usage,
                               std::string modelDType, const bool output)
{
	NeuralPortSpec spec;
	spec.kind = NeuralPortKind::Image;
	spec.name = std::move(name);
	spec.type = output ? "image2D" : (format == GraphFormat::R32Uint ? "usampler2D" : "sampler2D");
	spec.modelDType = std::move(modelDType);
	const auto info = QueryNeuralFormat(format);
	spec.storageDType = std::string(info->storageDType);
	spec.shape = {std::string("H"), std::string("W"), static_cast<int64_t>(info->channels)};
	spec.format = format;
	spec.usage = usage;
	return spec;
}

NeuralPortSpec NeuralCameraPort(std::string name)
{
	NeuralPortSpec spec;
	spec.kind = NeuralPortKind::Camera;
	spec.name = std::move(name);
	spec.type = "CameraUBO";
	return spec;
}

NeuralPortSpec NeuralBufferPort(std::string name, std::string type = "StorageBuffer",
                                std::string dtype = "float32",
                                std::vector<NeuralDimension> shape = {std::string("N"), std::int64_t{12}})
{
	NeuralPortSpec spec;
	spec.kind = NeuralPortKind::Buffer;
	spec.name = std::move(name);
	spec.type = std::move(type);
	spec.modelDType = dtype;
	spec.storageDType = dtype;
	spec.shape = std::move(shape);
	return spec;
}

std::shared_ptr<ShaderGPU> MakeNeuralTestShader(const vk::raii::Device& device,
                                                NeuralManifest manifest = IdentityNeuralManifest())
{
	render::UploadShaderRequest request;
	request.shaderId = 1;
	request.version = 1;
	request.primaryType = ShaderType::NEURAL;
	render::ShaderStageUpload stage;
	stage.code = "def run(context):\n    return context\n";
	stage.neuralManifest = std::move(manifest);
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

	auto shader = MakeNeuralTestShader(*m_device);
	NeuralPass pass(shader);
	const CPUPorts ports = NeuralPassPorts(IdentityNeuralManifest());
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

const GraphBufferBarrierOp* FindBufferOp(const GraphPhaseOps& ops, const Buffer* buffer)
{
	for (const GraphBufferBarrierOp& op : ops.buffers)
		if (op.buffer == buffer)
			return &op;
	return nullptr;
}

NeuralManifest LightingBufferManifest()
{
	NeuralManifest manifest;
	manifest.inputs.push_back(NeuralImagePort("image", GraphFormat::Rgba16f,
	                                          GraphUsage::StorageSampled, "float16", false));
	manifest.inputs.push_back(NeuralBufferPort("points", "StorageBuffer", "float32",
	                                           {std::string("N"), std::int64_t{12}}));
	manifest.inputs.push_back(NeuralBufferPort("spots", "StorageBuffer", "float32",
	                                           {std::string("N"), std::int64_t{16}}));
	manifest.outputs.push_back(NeuralImagePort("outputImage", GraphFormat::Rgba16f,
	                                           GraphUsage::StorageSampled, "float16", true));
	return manifest;
}

NeuralManifest LightingPointsManifest()
{
	NeuralManifest manifest;
	manifest.inputs.push_back(NeuralBufferPort("points", "StorageBuffer", "float32",
	                                           {std::string("N"), std::int64_t{12}}));
	manifest.outputs.push_back(NeuralImagePort("outputImage", GraphFormat::Rgba16f,
	                                           GraphUsage::StorageSampled, "float16", true));
	return manifest;
}

void BuildLightingBufferGraph(RenderGraph& graph,
                              PortPass& producer,
                              NeuralPass& neural,
                              PortPass& consumer,
                              const NeuralManifest& manifest)
{
	CPUPorts producerPorts;
	producerPorts.kind = "ProducerPass";
	producerPorts.ports = {
		{"image", PortDirection::Output, "image2D", 0, 0, StorageTag()},
	};
	CPUPorts consumerPorts;
	consumerPorts.kind = "ConsumerPass";
	consumerPorts.ports = {
		{"outputImage", PortDirection::Input, "sampler2D", 0, 0},
	};
	auto* producerNode = graph.AddPass(&producer, producerPorts, {}, "producer");
	auto* neuralNode = graph.AddPass(&neural, NeuralPassPorts(manifest), {}, "neural");
	auto* consumerNode = graph.AddPass(&consumer, consumerPorts, {}, "consumer");
	auto* lightingNode = graph.AddDataSource("LightingData", "lights");
	ASSERT_NE(producerNode, nullptr);
	ASSERT_NE(neuralNode, nullptr);
	ASSERT_NE(consumerNode, nullptr);
	ASSERT_NE(lightingNode, nullptr);
	ASSERT_TRUE(graph.Connect(producerNode, "image", neuralNode, "image"));
	ASSERT_TRUE(graph.Connect(lightingNode, "pointLights", neuralNode, "points"));
	ASSERT_TRUE(graph.Connect(lightingNode, "spotLights", neuralNode, "spots"));
	ASSERT_TRUE(graph.Connect(neuralNode, "outputImage", consumerNode, "outputImage"));
	graph.Compile();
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
		{"inputTexture", PortDirection::Input, GraphImageUsage::SampledRead,
		 GraphAccessPhase::NeuralWrite},
		{"outputImage", PortDirection::Output, GraphImageUsage::StorageWrite,
		 GraphAccessPhase::NeuralRead},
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
	CPUPorts neuralPorts = NeuralPassPorts(IdentityNeuralManifest());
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

namespace {

constexpr std::array<std::uint8_t, 8> kClearRgba16fBytes{
	0x00, 0x34, 0x00, 0x38, 0x00, 0x3A, 0x00, 0x3C};

const bridge::BackendSelection kCpuSelection{bridge::Backend::CPU, 0, {}};
const bridge::BackendSelection kCudaSelection{bridge::Backend::CUDA, 0, {}};

const std::uint8_t* ViewBytes(const bridge::ExternalMemoryView& view)
{
	return reinterpret_cast<const std::uint8_t*>(
		static_cast<std::uintptr_t>(view.nativeHandle));
}

std::uint8_t* MutableViewBytes(const bridge::ExternalMemoryView& view)
{
	return reinterpret_cast<std::uint8_t*>(
		static_cast<std::uintptr_t>(view.nativeHandle));
}

void ExpectNoBufferOps(const GraphBarrierPlan& plan)
{
	for (const GraphNodeBarrierPlan& node : plan.nodes)
	{
		EXPECT_TRUE(node.passBefore.buffers.empty());
		EXPECT_TRUE(node.passAfter.buffers.empty());
		EXPECT_TRUE(node.neuralReadBefore.buffers.empty());
		EXPECT_TRUE(node.neuralReadAfter.buffers.empty());
		EXPECT_TRUE(node.neuralWriteBefore.buffers.empty());
		EXPECT_TRUE(node.neuralWriteAfter.buffers.empty());
	}
	EXPECT_TRUE(plan.finalBufferStates.empty());
}

void ExpectNeuralRequestImage(const render::NeuralInputBinding& input,
                              const char* name,
                              const char* modelDType,
                              const bridge::DType dtype,
                              const std::vector<int64_t>& shape)
{
	EXPECT_EQ(input.name, name);
	EXPECT_EQ(input.kind, render::NeuralBindingKind::Image);
	EXPECT_EQ(input.modelDType, modelDType);
	EXPECT_EQ(input.tensor.dtype, dtype);
	EXPECT_EQ(input.tensor.shape, shape);
	EXPECT_EQ(input.view.kind, bridge::ExternalMemoryKind::HostPointer);
	EXPECT_NE(input.view.nativeHandle, 0u);
	EXPECT_GT(input.view.allocationSize, 0u);
}

void ExpectNeuralRequestOutput(const render::NeuralOutputBinding& output,
                               const char* name,
                               const char* modelDType,
                               const bridge::DType dtype,
                               const std::vector<int64_t>& shape)
{
	EXPECT_EQ(output.name, name);
	EXPECT_EQ(output.modelDType, modelDType);
	EXPECT_EQ(output.tensor.dtype, dtype);
	EXPECT_EQ(output.tensor.shape, shape);
	EXPECT_EQ(output.view.kind, bridge::ExternalMemoryKind::HostPointer);
	EXPECT_NE(output.view.nativeHandle, 0u);
	EXPECT_GT(output.view.allocationSize, 0u);
}

} // namespace

TEST_F(NeuralPassAccessTest, DeclaresSplitPhaseHostBufferAccesses)
{
	if (!m_hasVulkan)
		GTEST_SKIP() << "No Vulkan-capable GPU found.";

	NeuralPass pass(MakeNeuralTestShader(*m_device));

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

	ASSERT_EQ(pass.InputBindings().size(), 1u);
	ASSERT_EQ(pass.OutputBindings().size(), 1u);
	const render::NeuralInputBinding& imageInput = pass.InputBindings()[0];
	const render::NeuralOutputBinding& imageOutput = pass.OutputBindings()[0];
	EXPECT_EQ(imageInput.view.kind, bridge::ExternalMemoryKind::HostPointer);
	EXPECT_NE(imageInput.view.nativeHandle, 0u);
	EXPECT_GT(imageInput.view.allocationSize, 0u);
	EXPECT_EQ(imageOutput.view.kind, bridge::ExternalMemoryKind::HostPointer);
	EXPECT_NE(imageOutput.view.nativeHandle, 0u);
	EXPECT_GT(imageOutput.view.allocationSize, 0u);

	const vk::DeviceSize imageBytes =
		static_cast<vk::DeviceSize>(ctx.width) * ctx.height * 8;
	const auto inputBinding = cache.AcquireNeuralBuffer(
		"NeuralPass::Input::image", imageBytes, kCpuSelection);
	const auto outputBinding = cache.AcquireNeuralBuffer(
		"NeuralPass::Output::outputImage", imageBytes, kCpuSelection);
	ASSERT_NE(inputBinding, nullptr);
	ASSERT_NE(outputBinding, nullptr);
	EXPECT_EQ(inputBinding->ByteSize(), imageBytes);
	EXPECT_EQ(outputBinding->ByteSize(), imageBytes);
	EXPECT_EQ(inputBinding->View().nativeHandle, imageInput.view.nativeHandle);
	EXPECT_EQ(inputBinding->View().allocationSize, imageInput.view.allocationSize);
	EXPECT_EQ(outputBinding->View().nativeHandle, imageOutput.view.nativeHandle);
	EXPECT_EQ(outputBinding->View().allocationSize, imageOutput.view.allocationSize);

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
	EXPECT_TRUE(buffers.empty());

	GraphNodeAccess access;
	access.images = images;
	access.buffers = buffers;
	GroupGraphAccessesByPhase(access);
	const GraphBarrierPlan plan =
		PlanGraphBarriers(std::span<const GraphNodeAccess>(&access, 1));
	ASSERT_EQ(plan.nodes.size(), 1u);
	const GraphNodeBarrierPlan& nodePlan = plan.nodes[0];
	ASSERT_EQ(nodePlan.neuralReadBefore.images.size(), 1u);
	EXPECT_EQ(nodePlan.neuralReadBefore.images[0].image, &input);
	EXPECT_EQ(nodePlan.neuralReadBefore.images[0].before, ImageState::Undefined);
	EXPECT_EQ(nodePlan.neuralReadBefore.images[0].after, ImageState::TransferSrc);
	ASSERT_EQ(nodePlan.neuralWriteBefore.images.size(), 1u);
	EXPECT_EQ(nodePlan.neuralWriteBefore.images[0].image, &output);
	EXPECT_EQ(nodePlan.neuralWriteBefore.images[0].before, ImageState::Undefined);
	EXPECT_EQ(nodePlan.neuralWriteBefore.images[0].after, ImageState::TransferDst);
	EXPECT_TRUE(nodePlan.neuralReadAfter.images.empty());
	EXPECT_TRUE(nodePlan.neuralWriteAfter.images.empty());
	ExpectNoBufferOps(plan);
	EXPECT_EQ(plan.finalImageStates.at(&input), ImageState::TransferSrc);
	EXPECT_EQ(plan.finalImageStates.at(&output), ImageState::TransferDst);
}

TEST_F(NeuralPassAccessTest, DeclaresPerPortSplitPhaseAccesses)
{
	if (!m_hasVulkan)
		GTEST_SKIP() << "No Vulkan-capable GPU found.";

	NeuralManifest manifest;
	manifest.inputs.push_back(NeuralImagePort("color", GraphFormat::Rgba16f,
	                                          GraphUsage::StorageSampled, "float16", false));
	manifest.inputs.push_back(NeuralImagePort("depth", GraphFormat::D32Sfloat,
	                                          GraphUsage::DepthSampled, "float32", false));
	manifest.outputs.push_back(NeuralImagePort("colorOut", GraphFormat::Rgba16f,
	                                           GraphUsage::StorageSampled, "float32", true));
	manifest.outputs.push_back(NeuralImagePort("countsOut", GraphFormat::R32Uint,
	                                           GraphUsage::StorageSampled, "int32", true));

	NeuralPass pass(MakeNeuralTestShader(*m_device, manifest), "NeuralPass/neural");

	RenderCache cache(*m_device, PhysicalDevice());
	RenderContext ctx;
	ctx.width = 8;
	ctx.height = 8;
	ctx.frameIndex = 0;

	const auto planImage = [&](std::string key, const GraphFormat format,
	                           const GraphUsage usage) -> Image&
	{
		cache.PlanResource(key, GraphOutputTag{format, usage, GraphExtent::Render, GraphLayers::Single});
		return cache.GetResource(key, {8, 8});
	};
	Image& colorIn = planImage("producer/color", GraphFormat::Rgba16f, GraphUsage::StorageSampled);
	Image& depthIn = planImage("producer/depth", GraphFormat::D32Sfloat, GraphUsage::DepthSampled);
	Image& colorOut = planImage("neural/colorOut", GraphFormat::Rgba16f, GraphUsage::StorageSampled);
	Image& countsOut = planImage("neural/countsOut", GraphFormat::R32Uint, GraphUsage::StorageSampled);

	const std::vector<GraphPortAccessOverride> overrides = pass.GraphPortAccessOverrides();
	ASSERT_EQ(overrides.size(), 4u);
	EXPECT_EQ(overrides[0].port, "color");
	EXPECT_EQ(overrides[0].direction, PortDirection::Input);
	EXPECT_EQ(overrides[0].usage, GraphImageUsage::TransferRead);
	EXPECT_EQ(overrides[0].phase, GraphAccessPhase::NeuralRead);
	EXPECT_EQ(overrides[1].port, "depth");
	EXPECT_EQ(overrides[1].direction, PortDirection::Input);
	EXPECT_EQ(overrides[1].usage, GraphImageUsage::TransferRead);
	EXPECT_EQ(overrides[1].phase, GraphAccessPhase::NeuralRead);
	EXPECT_EQ(overrides[2].port, "colorOut");
	EXPECT_EQ(overrides[2].direction, PortDirection::Output);
	EXPECT_EQ(overrides[2].usage, GraphImageUsage::TransferWrite);
	EXPECT_EQ(overrides[2].phase, GraphAccessPhase::NeuralWrite);
	EXPECT_EQ(overrides[3].port, "countsOut");
	EXPECT_EQ(overrides[3].direction, PortDirection::Output);
	EXPECT_EQ(overrides[3].usage, GraphImageUsage::TransferWrite);
	EXPECT_EQ(overrides[3].phase, GraphAccessPhase::NeuralWrite);

	PassResources resources;
	resources.SetInput("color", &colorIn);
	resources.SetInput("depth", &depthIn);
	resources.SetOutput("colorOut", &colorOut);
	resources.SetOutput("countsOut", &countsOut);
	PassFrame frame{cache, ctx, std::move(resources), 0};
	pass.PrepareGraphFrame(frame);

	const auto& inputs = pass.InputBindings();
	ASSERT_EQ(inputs.size(), 2u);
	EXPECT_EQ(inputs[0].name, "color");
	EXPECT_EQ(inputs[0].kind, render::NeuralBindingKind::Image);
	EXPECT_EQ(inputs[0].modelDType, "float16");
	EXPECT_EQ(inputs[0].tensor.dtype, bridge::DType::Float16);
	EXPECT_EQ(inputs[0].tensor.shape, (std::vector<int64_t>{8, 8, 4}));
	EXPECT_EQ(inputs[0].view.kind, bridge::ExternalMemoryKind::HostPointer);
	EXPECT_NE(inputs[0].view.nativeHandle, 0u);
	EXPECT_EQ(inputs[1].name, "depth");
	EXPECT_EQ(inputs[1].kind, render::NeuralBindingKind::Image);
	EXPECT_EQ(inputs[1].modelDType, "float32");
	EXPECT_EQ(inputs[1].tensor.dtype, bridge::DType::Float32);
	EXPECT_EQ(inputs[1].tensor.shape, (std::vector<int64_t>{8, 8, 1}));
	EXPECT_EQ(inputs[1].view.kind, bridge::ExternalMemoryKind::HostPointer);
	EXPECT_NE(inputs[1].view.nativeHandle, 0u);

	const auto& outputs = pass.OutputBindings();
	ASSERT_EQ(outputs.size(), 2u);
	EXPECT_EQ(outputs[0].name, "colorOut");
	EXPECT_EQ(outputs[0].modelDType, "float32");
	EXPECT_EQ(outputs[0].tensor.dtype, bridge::DType::Float16);
	EXPECT_EQ(outputs[0].tensor.shape, (std::vector<int64_t>{8, 8, 4}));
	EXPECT_EQ(outputs[0].view.kind, bridge::ExternalMemoryKind::HostPointer);
	EXPECT_NE(outputs[0].view.nativeHandle, 0u);
	EXPECT_EQ(outputs[1].name, "countsOut");
	EXPECT_EQ(outputs[1].modelDType, "int32");
	EXPECT_EQ(outputs[1].tensor.dtype, bridge::DType::UInt32);
	EXPECT_EQ(outputs[1].tensor.shape, (std::vector<int64_t>{8, 8, 1}));
	EXPECT_EQ(outputs[1].view.kind, bridge::ExternalMemoryKind::HostPointer);
	EXPECT_NE(outputs[1].view.nativeHandle, 0u);

	const vk::DeviceSize colorBytes = 8u * 8u * 8u;
	const vk::DeviceSize depthBytes = 8u * 8u * 4u;
	const vk::DeviceSize countsBytes = 8u * 8u * 4u;
	const auto colorInBuffer = cache.AcquireNeuralBuffer(
		"NeuralPass/neural::Input::color", colorBytes, kCpuSelection);
	const auto depthInBuffer = cache.AcquireNeuralBuffer(
		"NeuralPass/neural::Input::depth", depthBytes, kCpuSelection);
	const auto colorOutBuffer = cache.AcquireNeuralBuffer(
		"NeuralPass/neural::Output::colorOut", colorBytes, kCpuSelection);
	const auto countsOutBuffer = cache.AcquireNeuralBuffer(
		"NeuralPass/neural::Output::countsOut", countsBytes, kCpuSelection);
	ASSERT_NE(colorInBuffer, nullptr);
	ASSERT_NE(depthInBuffer, nullptr);
	ASSERT_NE(colorOutBuffer, nullptr);
	ASSERT_NE(countsOutBuffer, nullptr);
	EXPECT_EQ(colorInBuffer->ByteSize(), colorBytes);
	EXPECT_EQ(depthInBuffer->ByteSize(), depthBytes);
	EXPECT_EQ(colorOutBuffer->ByteSize(), colorBytes);
	EXPECT_EQ(countsOutBuffer->ByteSize(), countsBytes);
	EXPECT_EQ(colorInBuffer->View().nativeHandle, inputs[0].view.nativeHandle);
	EXPECT_EQ(colorInBuffer->View().allocationSize, inputs[0].view.allocationSize);
	EXPECT_EQ(depthInBuffer->View().nativeHandle, inputs[1].view.nativeHandle);
	EXPECT_EQ(depthInBuffer->View().allocationSize, inputs[1].view.allocationSize);
	EXPECT_EQ(colorOutBuffer->View().nativeHandle, outputs[0].view.nativeHandle);
	EXPECT_EQ(colorOutBuffer->View().allocationSize, outputs[0].view.allocationSize);
	EXPECT_EQ(countsOutBuffer->View().nativeHandle, outputs[1].view.nativeHandle);
	EXPECT_EQ(countsOutBuffer->View().allocationSize, outputs[1].view.allocationSize);

	std::vector<GraphImageAccess> images;
	AppendPortImageAccess("color", PortDirection::Input, "sampler2D", &colorIn, overrides,
	                      GraphAccessPhase::Pass, images);
	AppendPortImageAccess("depth", PortDirection::Input, "sampler2D", &depthIn, overrides,
	                      GraphAccessPhase::Pass, images);
	AppendPortImageAccess("colorOut", PortDirection::Output, "image2D", &colorOut, overrides,
	                      GraphAccessPhase::Pass, images);
	AppendPortImageAccess("countsOut", PortDirection::Output, "image2D", &countsOut, overrides,
	                      GraphAccessPhase::Pass, images);
	std::vector<GraphBufferAccess> buffers;
	pass.CollectGraphAccesses(frame, images, buffers);

	ASSERT_EQ(images.size(), 4u);
	EXPECT_EQ(images[0].image, &colorIn);
	EXPECT_EQ(images[0].usage, GraphImageUsage::TransferRead);
	EXPECT_EQ(images[0].phase, GraphAccessPhase::NeuralRead);
	EXPECT_EQ(images[1].image, &depthIn);
	EXPECT_EQ(images[1].usage, GraphImageUsage::TransferRead);
	EXPECT_EQ(images[1].phase, GraphAccessPhase::NeuralRead);
	EXPECT_EQ(images[2].image, &colorOut);
	EXPECT_EQ(images[2].usage, GraphImageUsage::TransferWrite);
	EXPECT_EQ(images[2].phase, GraphAccessPhase::NeuralWrite);
	EXPECT_EQ(images[3].image, &countsOut);
	EXPECT_EQ(images[3].usage, GraphImageUsage::TransferWrite);
	EXPECT_EQ(images[3].phase, GraphAccessPhase::NeuralWrite);
	EXPECT_TRUE(buffers.empty());

	GraphNodeAccess access;
	access.images = images;
	access.buffers = buffers;
	GroupGraphAccessesByPhase(access);
	ASSERT_EQ(access.images.size(), 4u);
	EXPECT_EQ(access.images[0].phase, GraphAccessPhase::NeuralRead);
	EXPECT_EQ(access.images[1].phase, GraphAccessPhase::NeuralRead);
	EXPECT_EQ(access.images[2].phase, GraphAccessPhase::NeuralWrite);
	EXPECT_EQ(access.images[3].phase, GraphAccessPhase::NeuralWrite);
	EXPECT_TRUE(access.buffers.empty());
	const GraphBarrierPlan plan =
		PlanGraphBarriers(std::span<const GraphNodeAccess>(&access, 1));
	ExpectNoBufferOps(plan);
}

TEST_F(NeuralPassAccessTest, SameNameInputAndOutputUseDirectionAwareAccesses)
{
	if (!m_hasVulkan)
		GTEST_SKIP() << "No Vulkan-capable GPU found.";

	NeuralManifest manifest;
	manifest.inputs.push_back(NeuralImagePort("x", GraphFormat::Rgba16f,
	                                          GraphUsage::StorageSampled, "float16", false));
	manifest.outputs.push_back(NeuralImagePort("x", GraphFormat::Rgba16f,
	                                           GraphUsage::StorageSampled, "float16", true));

	const std::shared_ptr<ShaderGPU> shader = MakeNeuralTestShader(*m_device, manifest);
	PortPass producer("ProducerPass");
	NeuralPass neural(shader);
	PortPass consumer("ConsumerPass");
	RenderGraph graph;

	CPUPorts producerPorts;
	producerPorts.kind = "ProducerPass";
	producerPorts.ports = {
		{"src", PortDirection::Output, "image2D", 0, 0, StorageTag()},
	};
	CPUPorts consumerPorts;
	consumerPorts.kind = "ConsumerPass";
	consumerPorts.ports = {
		{"dst", PortDirection::Input, "sampler2D", 0, 0},
	};

	auto* producerNode = graph.AddPass(&producer, producerPorts, {}, "producer");
	auto* neuralNode = graph.AddPass(&neural, NeuralPassPorts(manifest), {}, "neural");
	auto* consumerNode = graph.AddPass(&consumer, consumerPorts, {}, "consumer");
	ASSERT_NE(producerNode, nullptr);
	ASSERT_NE(neuralNode, nullptr);
	ASSERT_NE(consumerNode, nullptr);
	ASSERT_TRUE(graph.Connect(producerNode, "src", neuralNode, "x"));
	ASSERT_TRUE(graph.Connect(neuralNode, "x", consumerNode, "dst"));

	const std::vector<GraphPortAccessOverride> overrides = neural.GraphPortAccessOverrides();
	ASSERT_EQ(overrides.size(), 2u);
	EXPECT_EQ(overrides[0].port, "x");
	EXPECT_EQ(overrides[0].direction, PortDirection::Input);
	EXPECT_EQ(overrides[0].usage, GraphImageUsage::TransferRead);
	EXPECT_EQ(overrides[0].phase, GraphAccessPhase::NeuralRead);
	EXPECT_EQ(overrides[1].port, "x");
	EXPECT_EQ(overrides[1].direction, PortDirection::Output);
	EXPECT_EQ(overrides[1].usage, GraphImageUsage::TransferWrite);
	EXPECT_EQ(overrides[1].phase, GraphAccessPhase::NeuralWrite);

	graph.Compile();
	const RenderPlanNode* planNode = graph.ExecutionPlan().FindNode("neural");
	ASSERT_NE(planNode, nullptr);
	ASSERT_EQ(planNode->overrides.size(), 2u);
	EXPECT_EQ(planNode->overrides[0].direction, PortDirection::Input);
	EXPECT_EQ(planNode->overrides[1].direction, PortDirection::Output);
	ASSERT_EQ(planNode->images.size(), 2u);
	EXPECT_FALSE(planNode->images[0].ownOutput);
	EXPECT_EQ(planNode->images[0].resourceKey, "producer/src");
	EXPECT_EQ(planNode->images[0].usage, GraphImageUsage::TransferRead);
	EXPECT_EQ(planNode->images[0].phase, GraphAccessPhase::NeuralRead);
	EXPECT_TRUE(planNode->images[1].ownOutput);
	EXPECT_EQ(planNode->images[1].resourceKey, "neural/x");
	EXPECT_EQ(planNode->images[1].usage, GraphImageUsage::TransferWrite);
	EXPECT_EQ(planNode->images[1].phase, GraphAccessPhase::NeuralWrite);

	RenderCache cache(*m_device, PhysicalDevice());
	cache.PlanResource("producer/src", StorageTag());
	cache.PlanResource("neural/x", StorageTag());
	const vk::Extent2D extent{16, 16};
	Image& source = cache.GetResource("producer/src", extent);
	ClearToColor(source);
	Image& output = cache.GetResource("neural/x", extent);

	RenderContext ctx;
	ctx.width = extent.width;
	ctx.height = extent.height;
	ctx.frameIndex = 0;
	GPUProfiler profiler;
	FrameProfile profile;
	int executorCalls = 0;
	bridge::ExternalMemoryView inputView{};
	bridge::ExternalMemoryView outputView{};
	render::NeuralPassExecutor executor;
	executor.run = [&](const render::NeuralPassRequest& request)
	{
		++executorCalls;
		ASSERT_EQ(request.inputs.size(), 1u);
		ASSERT_EQ(request.outputs.size(), 1u);
		EXPECT_EQ(request.inputs[0].name, "x");
		EXPECT_EQ(request.outputs[0].name, "x");
		EXPECT_EQ(request.inputs[0].view.kind, bridge::ExternalMemoryKind::HostPointer);
		EXPECT_EQ(request.outputs[0].view.kind, bridge::ExternalMemoryKind::HostPointer);
		inputView = request.inputs[0].view;
		outputView = request.outputs[0].view;
		const std::uint8_t* inputBytes = ViewBytes(request.inputs[0].view);
		ASSERT_NE(inputBytes, nullptr);
		EXPECT_EQ(std::memcmp(inputBytes, kClearRgba16fBytes.data(),
		                      kClearRgba16fBytes.size()), 0);
		const std::size_t imageBytes =
			static_cast<std::size_t>(extent.width) * extent.height * 8;
		ASSERT_GE(request.inputs[0].tensor.ByteSize(), kClearRgba16fBytes.size());
		EXPECT_EQ(std::memcmp(inputBytes + imageBytes - kClearRgba16fBytes.size(),
		                      kClearRgba16fBytes.data(), kClearRgba16fBytes.size()), 0);
		auto* outputData = reinterpret_cast<std::uint16_t*>(
			static_cast<std::uintptr_t>(request.outputs[0].view.nativeHandle));
		ASSERT_NE(outputData, nullptr);
		const std::size_t halfCount = imageBytes / 2;
		for (std::size_t index = 0; index < halfCount; ++index)
			outputData[index] = 0x3C00;
	};
	const RenderGraph::NeuralExecution neuralExecution =
		MakeCpuNeuralExecution(*m_device, *m_queue, executor);
	auto& cmd = BeginCmd();
	graph.Execute(*cmd, cache, ctx, profiler, profile, &neuralExecution);
	EndSubmitWait(cmd);

	ASSERT_EQ(executorCalls, 1);
	EXPECT_EQ(producer.m_records.load(), 1);
	EXPECT_EQ(consumer.m_records.load(), 1);
	EXPECT_EQ(source.State(), ImageState::TransferSrc);
	EXPECT_EQ(output.State(), ImageState::ColorShaderRead);

	const vk::DeviceSize imageBytes =
		static_cast<vk::DeviceSize>(extent.width) * extent.height * 8;
	const auto inputBinding = cache.AcquireNeuralBuffer(
		"NeuralPass::Input::x", imageBytes, kCpuSelection);
	const auto outputBinding = cache.AcquireNeuralBuffer(
		"NeuralPass::Output::x", imageBytes, kCpuSelection);
	ASSERT_NE(inputBinding, nullptr);
	ASSERT_NE(outputBinding, nullptr);
	EXPECT_EQ(inputBinding->ByteSize(), imageBytes);
	EXPECT_EQ(outputBinding->ByteSize(), imageBytes);
	EXPECT_NE(inputBinding.get(), outputBinding.get());
	EXPECT_NE(inputBinding->View().nativeHandle, outputBinding->View().nativeHandle);
	EXPECT_EQ(inputBinding->View().nativeHandle, inputView.nativeHandle);
	EXPECT_EQ(inputBinding->View().allocationSize, inputView.allocationSize);
	EXPECT_EQ(outputBinding->View().nativeHandle, outputView.nativeHandle);
	EXPECT_EQ(outputBinding->View().allocationSize, outputView.allocationSize);
	const std::uint8_t* inputBytes = ViewBytes(inputBinding->View());
	ASSERT_NE(inputBytes, nullptr);
	EXPECT_EQ(std::memcmp(inputBytes, kClearRgba16fBytes.data(),
	                      kClearRgba16fBytes.size()), 0);

	const size_t neuralIndex = PlanIndex(graph.ExecutionPlan(), "neural");
	ASSERT_NE(neuralIndex, static_cast<size_t>(-1));
	const GraphBarrierPlan& plan = graph.LastBarrierPlan();
	ASSERT_EQ(plan.nodes.size(), 3u);
	const GraphNodeBarrierPlan& nodePlan = plan.nodes[neuralIndex];
	ASSERT_EQ(nodePlan.neuralReadBefore.images.size(), 1u);
	EXPECT_EQ(nodePlan.neuralReadBefore.images[0].image, &source);
	EXPECT_EQ(nodePlan.neuralReadBefore.images[0].before, ImageState::ShaderWrite);
	EXPECT_EQ(nodePlan.neuralReadBefore.images[0].after, ImageState::TransferSrc);
	ASSERT_EQ(nodePlan.neuralWriteBefore.images.size(), 1u);
	EXPECT_EQ(nodePlan.neuralWriteBefore.images[0].image, &output);
	EXPECT_EQ(nodePlan.neuralWriteBefore.images[0].before, ImageState::Undefined);
	EXPECT_EQ(nodePlan.neuralWriteBefore.images[0].after, ImageState::TransferDst);
	EXPECT_TRUE(nodePlan.neuralReadAfter.images.empty());
	EXPECT_TRUE(nodePlan.neuralWriteAfter.images.empty());
	ExpectNoBufferOps(plan);
	EXPECT_EQ(plan.finalImageStates.at(&source), ImageState::TransferSrc);
	EXPECT_EQ(plan.finalImageStates.at(&output), ImageState::ColorShaderRead);

	const std::vector<uint8_t> pixel = output.PickPixel(
		*m_device, PhysicalDevice(), *m_queue, m_graphicsQueueFamily, 0, 0);
	ASSERT_EQ(pixel.size(), 8u);
	for (uint32_t channel = 0; channel < 4; ++channel)
	{
		EXPECT_EQ(pixel[channel * 2], 0x00);
		EXPECT_EQ(pixel[channel * 2 + 1], 0x3C);
	}
}

TEST_F(NeuralPassAccessTest, MakeNeuralRequestCarriesAllInputsOutputsAndCameras)
{
	if (!m_hasVulkan)
		GTEST_SKIP() << "No Vulkan-capable GPU found.";

	NeuralManifest manifest;
	manifest.inputs.push_back(NeuralImagePort("color", GraphFormat::Rgba16f,
	                                          GraphUsage::StorageSampled, "float16", false));
	manifest.inputs.push_back(NeuralCameraPort("view"));
	manifest.inputs.push_back(NeuralImagePort("mask", GraphFormat::R8Unorm,
	                                          GraphUsage::StorageSampled, "float32", false));
	manifest.inputs.push_back(NeuralBufferPort("weights", "StorageBuffer", "float32",
	                                           {std::string("N"), std::int64_t{12}}));
	manifest.inputs.push_back(NeuralCameraPort("extra"));
	manifest.outputs.push_back(NeuralImagePort("mainOut", GraphFormat::Rgba16f,
	                                           GraphUsage::StorageSampled, "float32", true));
	manifest.outputs.push_back(NeuralImagePort("countsOut", GraphFormat::R32Uint,
	                                           GraphUsage::StorageSampled, "int32", true));

	const std::shared_ptr<ShaderGPU> shader = MakeNeuralTestShader(*m_device, manifest);
	PortPass producer("ProducerPass");
	NeuralPass neural(shader);
	PortPass consumer("ConsumerPass");
	RenderGraph graph;

	CPUPorts producerPorts;
	producerPorts.kind = "ProducerPass";
	producerPorts.ports = {
		{"color", PortDirection::Output, "image2D", 0, 0, StorageTag()},
		{"mask", PortDirection::Output, "image2D", 1, 0,
		 GraphOutputTag{GraphFormat::R8Unorm, GraphUsage::StorageSampled}},
	};
	CPUPorts consumerPorts;
	consumerPorts.kind = "ConsumerPass";
	consumerPorts.ports = {
		{"inColor", PortDirection::Input, "sampler2D", 0, 0},
		{"inCounts", PortDirection::Input, "usampler2D", 1, 0},
	};

	auto* producerNode = graph.AddPass(&producer, producerPorts, {}, "producer");
	auto* neuralNode = graph.AddPass(&neural, NeuralPassPorts(manifest), {}, "neural");
	auto* consumerNode = graph.AddPass(&consumer, consumerPorts, {}, "consumer");
	auto* cameraA = graph.AddDataSource("Camera", "camera_a");
	auto* cameraB = graph.AddDataSource("Camera", "camera_b");
	auto* lightingNode = graph.AddDataSource("LightingData", "lights");
	ASSERT_NE(producerNode, nullptr);
	ASSERT_NE(neuralNode, nullptr);
	ASSERT_NE(consumerNode, nullptr);
	ASSERT_NE(cameraA, nullptr);
	ASSERT_NE(cameraB, nullptr);
	ASSERT_NE(lightingNode, nullptr);

	ASSERT_TRUE(graph.Connect(producerNode, "color", neuralNode, "color"));
	ASSERT_TRUE(graph.Connect(producerNode, "mask", neuralNode, "mask"));
	ASSERT_TRUE(graph.Connect(cameraA, "camera", neuralNode, "view"));
	ASSERT_TRUE(graph.Connect(cameraB, "camera", neuralNode, "extra"));
	ASSERT_TRUE(graph.Connect(lightingNode, "pointLights", neuralNode, "weights"));
	ASSERT_TRUE(graph.Connect(neuralNode, "mainOut", consumerNode, "inColor"));
	ASSERT_TRUE(graph.Connect(neuralNode, "countsOut", consumerNode, "inCounts"));
	graph.Compile();

	const RenderPlanNode* planNode = graph.ExecutionPlan().FindNode("neural");
	ASSERT_NE(planNode, nullptr);
	EXPECT_TRUE(planNode->buffers.empty());

	RenderCache cache(*m_device, PhysicalDevice());
	auto lightingCache = std::make_unique<LightingCache>(
		*m_device, PhysicalDevice(), *m_queue, m_graphicsQueueFamily);
	LightingCache* lighting = lightingCache.get();
	cache.SetLightingCache(std::move(lightingCache));
	std::vector<PointLightStruct> lights(2);
	lights[0].power = 3.5f;
	lights[0].radius = 1.25f;
	lights[0].shadowMapIndex = -1;
	lights[1].power = 7.5f;
	lights[1].radius = 2.75f;
	lights[1].shadowMapIndex = -1;
	lighting->UpdatePointLights(lights);
	const Buffer* const sourcePointBuffer = lighting->GetPointLightSSBO();
	ASSERT_NE(sourcePointBuffer, nullptr);
	EXPECT_EQ(sourcePointBuffer->State(), BufferState::TransferDst);

	cache.PlanResource("producer/color", StorageTag());
	cache.PlanResource("producer/mask",
	                   GraphOutputTag{GraphFormat::R8Unorm, GraphUsage::StorageSampled});
	cache.PlanResource("neural/mainOut",
	                   GraphOutputTag{GraphFormat::Rgba16f, GraphUsage::StorageSampled});
	cache.PlanResource("neural/countsOut",
	                   GraphOutputTag{GraphFormat::R32Uint, GraphUsage::StorageSampled});

	glm::mat4 proj(1.0f);
	proj[0][0] = 2.0f;
	proj[1][1] = 3.0f;
	glm::mat4 view(1.0f);
	view[3][2] = -5.0f;
	cache.UpdateCamera(proj, view);

	RenderContext ctx;
	ctx.width = 16;
	ctx.height = 16;
	ctx.frameIndex = 0;
	GPUProfiler profiler;
	FrameProfile profile;

	int executorCalls = 0;
	render::NeuralPassRequest captured;
	render::NeuralPassExecutor executor;
	executor.run = [&](const render::NeuralPassRequest& request)
	{
		++executorCalls;
		captured.source = request.source;
		captured.inputs = request.inputs;
		captured.outputs = request.outputs;
		captured.selection = request.selection;
		captured.preference = request.preference;
		captured.deviceUUID = request.deviceUUID;
		ASSERT_EQ(request.inputs.size(), 5u);
		ASSERT_EQ(request.inputs[3].name, "weights");
		ASSERT_EQ(request.inputs[3].kind, render::NeuralBindingKind::Buffer);
		EXPECT_EQ(request.inputs[3].view.kind, bridge::ExternalMemoryKind::HostPointer);
		const auto* pointData = reinterpret_cast<const PointLightStruct*>(
			static_cast<std::uintptr_t>(request.inputs[3].view.nativeHandle));
		ASSERT_NE(pointData, nullptr);
		EXPECT_FLOAT_EQ(pointData[0].power, 3.5f);
		EXPECT_FLOAT_EQ(pointData[0].radius, 1.25f);
		EXPECT_FLOAT_EQ(pointData[1].power, 7.5f);
		EXPECT_FLOAT_EQ(pointData[1].radius, 2.75f);
	};
	const RenderGraph::NeuralExecution neuralExecution =
		MakeCpuNeuralExecution(*m_device, *m_queue, executor);
	auto& cmd = BeginCmd();
	graph.Execute(*cmd, cache, ctx, profiler, profile, &neuralExecution);
	EndSubmitWait(cmd);

	ASSERT_EQ(executorCalls, 1);
	ASSERT_EQ(captured.inputs.size(), 5u);
	ExpectNeuralRequestImage(captured.inputs[0], "color", "float16",
	                         bridge::DType::Float16, {16, 16, 4});
	EXPECT_EQ(captured.inputs[1].name, "view");
	EXPECT_EQ(captured.inputs[1].kind, render::NeuralBindingKind::Camera);
	ExpectNeuralRequestImage(captured.inputs[2], "mask", "float32",
	                         bridge::DType::UInt8, {16, 16, 1});
	EXPECT_EQ(captured.inputs[3].name, "weights");
	EXPECT_EQ(captured.inputs[3].kind, render::NeuralBindingKind::Buffer);
	EXPECT_EQ(captured.inputs[3].modelDType, "float32");
	EXPECT_EQ(captured.inputs[3].tensor.dtype, bridge::DType::Float32);
	EXPECT_EQ(captured.inputs[3].tensor.shape, (std::vector<int64_t>{2, 12}));
	EXPECT_EQ(captured.inputs[3].view.kind, bridge::ExternalMemoryKind::HostPointer);
	EXPECT_NE(captured.inputs[3].view.nativeHandle, 0u);
	EXPECT_GT(captured.inputs[3].view.allocationSize, 0u);
	EXPECT_EQ(captured.inputs[4].name, "extra");
	EXPECT_EQ(captured.inputs[4].kind, render::NeuralBindingKind::Camera);

	const CameraUBOData& cameraData = cache.GetCameraGPU().GetData();
	std::array<float, 16> expectedViewProj{};
	std::array<float, 16> expectedView{};
	std::memcpy(expectedViewProj.data(), &cameraData.viewProj[0][0], sizeof(expectedViewProj));
	std::memcpy(expectedView.data(), &cameraData.view[0][0], sizeof(expectedView));
	EXPECT_EQ(captured.inputs[1].camera.viewProj, expectedViewProj);
	EXPECT_EQ(captured.inputs[1].camera.view, expectedView);
	EXPECT_EQ(captured.inputs[4].camera.viewProj, expectedViewProj);
	EXPECT_EQ(captured.inputs[4].camera.view, expectedView);

	ASSERT_EQ(captured.outputs.size(), 2u);
	ExpectNeuralRequestOutput(captured.outputs[0], "mainOut", "float32",
	                          bridge::DType::Float16, {16, 16, 4});
	ExpectNeuralRequestOutput(captured.outputs[1], "countsOut", "int32",
	                          bridge::DType::UInt32, {16, 16, 1});
	EXPECT_EQ(captured.source, shader->GetStage(ShaderType::NEURAL).code);
	EXPECT_EQ(captured.selection.backend, bridge::Backend::CPU);
	EXPECT_EQ(captured.deviceUUID, neuralExecution.selection.deviceUUID);

	const vk::DeviceSize weightsBytes = 2u * sizeof(PointLightStruct);
	const auto weightsBuffer = cache.AcquireNeuralBuffer(
		"NeuralPass::Buffer::weights", weightsBytes, kCpuSelection);
	ASSERT_NE(weightsBuffer, nullptr);
	EXPECT_EQ(weightsBuffer->ByteSize(), weightsBytes);
	EXPECT_EQ(weightsBuffer->View().kind, bridge::ExternalMemoryKind::HostPointer);
	EXPECT_EQ(weightsBuffer->View().nativeHandle, captured.inputs[3].view.nativeHandle);
	EXPECT_EQ(weightsBuffer->View().allocationSize, captured.inputs[3].view.allocationSize);
	EXPECT_EQ(sourcePointBuffer->State(), BufferState::TransferSrc);

	const vk::DeviceSize colorBytes = 16u * 16u * 8u;
	const auto colorInBuffer = cache.AcquireNeuralBuffer(
		"NeuralPass::Input::color", colorBytes, kCpuSelection);
	const auto maskInBuffer = cache.AcquireNeuralBuffer(
		"NeuralPass::Input::mask", 16u * 16u * 1u, kCpuSelection);
	const auto mainOutBuffer = cache.AcquireNeuralBuffer(
		"NeuralPass::Output::mainOut", colorBytes, kCpuSelection);
	const auto countsOutBuffer = cache.AcquireNeuralBuffer(
		"NeuralPass::Output::countsOut", 16u * 16u * 4u, kCpuSelection);
	ASSERT_NE(colorInBuffer, nullptr);
	ASSERT_NE(maskInBuffer, nullptr);
	ASSERT_NE(mainOutBuffer, nullptr);
	ASSERT_NE(countsOutBuffer, nullptr);
	EXPECT_EQ(colorInBuffer->View().nativeHandle, captured.inputs[0].view.nativeHandle);
	EXPECT_EQ(maskInBuffer->View().nativeHandle, captured.inputs[2].view.nativeHandle);
	EXPECT_EQ(mainOutBuffer->View().nativeHandle, captured.outputs[0].view.nativeHandle);
	EXPECT_EQ(countsOutBuffer->View().nativeHandle, captured.outputs[1].view.nativeHandle);

	const size_t neuralIndex = PlanIndex(graph.ExecutionPlan(), "neural");
	ASSERT_NE(neuralIndex, static_cast<size_t>(-1));
	const GraphBarrierPlan& plan = graph.LastBarrierPlan();
	const GraphNodeBarrierPlan& nodePlan = plan.nodes[neuralIndex];
	ASSERT_EQ(nodePlan.neuralReadBefore.buffers.size(), 1u);
	EXPECT_EQ(nodePlan.neuralReadBefore.buffers[0].buffer, sourcePointBuffer);
	EXPECT_EQ(nodePlan.neuralReadBefore.buffers[0].before, BufferState::TransferDst);
	EXPECT_EQ(nodePlan.neuralReadBefore.buffers[0].after, BufferState::TransferSrc);
	EXPECT_TRUE(nodePlan.neuralReadAfter.buffers.empty());
	EXPECT_TRUE(nodePlan.neuralWriteBefore.buffers.empty());
	EXPECT_TRUE(nodePlan.neuralWriteAfter.buffers.empty());
	ASSERT_EQ(plan.finalBufferStates.size(), 1u);
	EXPECT_EQ(plan.finalBufferStates.at(const_cast<Buffer*>(sourcePointBuffer)),
	          BufferState::TransferSrc);
}

TEST_F(NeuralPassAccessTest, MultiPortSequentialAndParallelExecution)
{
	if (!m_hasVulkan)
		GTEST_SKIP() << "No Vulkan-capable GPU found.";

	NeuralManifest manifest;
	manifest.inputs.push_back(NeuralImagePort("color", GraphFormat::Rgba16f,
	                                          GraphUsage::StorageSampled, "float16", false));
	manifest.inputs.push_back(NeuralImagePort("mask", GraphFormat::R8Unorm,
	                                          GraphUsage::StorageSampled, "uint8", false));
	manifest.outputs.push_back(NeuralImagePort("outColor", GraphFormat::Rgba16f,
	                                           GraphUsage::StorageSampled, "float16", true));
	manifest.outputs.push_back(NeuralImagePort("outCounts", GraphFormat::R32Uint,
	                                           GraphUsage::StorageSampled, "int32", true));

	const auto runMode = [&](const bool parallel)
	{
		SCOPED_TRACE(parallel ? "parallel" : "sequential");
		const std::shared_ptr<ShaderGPU> shader = MakeNeuralTestShader(*m_device, manifest);
		PortPass producer("ProducerPass");
		NeuralPass neural(shader);
		PortPass consumer("ConsumerPass");
		RenderGraph graph;
		RenderCache cache(*m_device, PhysicalDevice());

		CPUPorts producerPorts;
		producerPorts.kind = "ProducerPass";
		producerPorts.ports = {
			{"color", PortDirection::Output, "image2D", 0, 0, StorageTag()},
			{"mask", PortDirection::Output, "image2D", 1, 0,
			 GraphOutputTag{GraphFormat::R8Unorm, GraphUsage::StorageSampled}},
		};
		CPUPorts consumerPorts;
		consumerPorts.kind = "ConsumerPass";
		consumerPorts.ports = {
			{"inColor", PortDirection::Input, "sampler2D", 0, 0},
			{"inCounts", PortDirection::Input, "usampler2D", 1, 0},
		};

		auto* producerNode = graph.AddPass(&producer, producerPorts, {}, "producer");
		auto* neuralNode = graph.AddPass(&neural, NeuralPassPorts(manifest), {}, "neural");
		auto* consumerNode = graph.AddPass(&consumer, consumerPorts, {}, "consumer");
		ASSERT_NE(producerNode, nullptr);
		ASSERT_NE(neuralNode, nullptr);
		ASSERT_NE(consumerNode, nullptr);
		ASSERT_TRUE(graph.Connect(producerNode, "color", neuralNode, "color"));
		ASSERT_TRUE(graph.Connect(producerNode, "mask", neuralNode, "mask"));
		ASSERT_TRUE(graph.Connect(neuralNode, "outColor", consumerNode, "inColor"));
		ASSERT_TRUE(graph.Connect(neuralNode, "outCounts", consumerNode, "inCounts"));
		graph.Compile();

		cache.PlanResource("producer/color", StorageTag());
		cache.PlanResource("producer/mask",
		                   GraphOutputTag{GraphFormat::R8Unorm, GraphUsage::StorageSampled});
		cache.PlanResource("neural/outColor",
		                   GraphOutputTag{GraphFormat::Rgba16f, GraphUsage::StorageSampled});
		cache.PlanResource("neural/outCounts",
		                   GraphOutputTag{GraphFormat::R32Uint, GraphUsage::StorageSampled});

		const vk::Extent2D extent{16, 16};
		Image& sourceColor = cache.GetResource("producer/color", extent);
		Image& sourceMask = cache.GetResource("producer/mask", extent);
		Image& outputColor = cache.GetResource("neural/outColor", extent);
		Image& outputCounts = cache.GetResource("neural/outCounts", extent);
		ClearToColor(sourceColor);
		ClearToColor(sourceMask);

		RenderContext ctx;
		ctx.width = extent.width;
		ctx.height = extent.height;
		ctx.frameIndex = 0;
		GPUProfiler profiler;
		FrameProfile profile;
		int executorCalls = 0;
		std::vector<render::NeuralInputBinding> lastInputs;
		std::vector<render::NeuralOutputBinding> lastOutputs;
		const std::size_t imageBytes =
			static_cast<std::size_t>(extent.width) * extent.height * 8;
		render::NeuralPassExecutor executor;
		executor.run = [&](const render::NeuralPassRequest& request)
		{
			++executorCalls;
			ASSERT_EQ(request.inputs.size(), 2u);
			ASSERT_EQ(request.outputs.size(), 2u);
			EXPECT_EQ(request.inputs[0].name, "color");
			EXPECT_EQ(request.inputs[1].name, "mask");
			EXPECT_EQ(request.outputs[0].name, "outColor");
			EXPECT_EQ(request.outputs[1].name, "outCounts");
			EXPECT_EQ(request.inputs[0].view.kind, bridge::ExternalMemoryKind::HostPointer);
			EXPECT_EQ(request.inputs[1].view.kind, bridge::ExternalMemoryKind::HostPointer);
			EXPECT_EQ(request.outputs[0].view.kind, bridge::ExternalMemoryKind::HostPointer);
			EXPECT_EQ(request.outputs[1].view.kind, bridge::ExternalMemoryKind::HostPointer);
			const std::uint8_t* colorBytes = ViewBytes(request.inputs[0].view);
			ASSERT_NE(colorBytes, nullptr);
			EXPECT_EQ(std::memcmp(colorBytes, kClearRgba16fBytes.data(),
			                      kClearRgba16fBytes.size()), 0);
			EXPECT_EQ(std::memcmp(colorBytes + imageBytes - kClearRgba16fBytes.size(),
			                      kClearRgba16fBytes.data(), kClearRgba16fBytes.size()), 0);
			const std::uint8_t* maskBytes = ViewBytes(request.inputs[1].view);
			ASSERT_NE(maskBytes, nullptr);
			EXPECT_EQ(maskBytes[0], 0x40u);
			lastInputs = request.inputs;
			lastOutputs = request.outputs;
		};
		const RenderGraph::NeuralExecution neuralExecution =
			MakeCpuNeuralExecution(*m_device, *m_queue, executor);
		ThreadPool pool(2);
		const RenderGraph::ParallelExecution parallelExec{
			&*m_device, m_queue.get(), m_graphicsQueueFamily, &pool};

		const auto executeFrame = [&]()
		{
			if (!parallel)
			{
				auto& cmd = BeginCmd();
				graph.Execute(*cmd, cache, ctx, profiler, profile, &neuralExecution);
				EndSubmitWait(cmd);
				return;
			}
			const RenderGraph::ExecutionResult result =
				graph.Execute(vk::CommandBuffer{}, cache, ctx, profiler, profile,
				              &neuralExecution, &parallelExec);
			WaitForCompletion(result);
		};

		for (int frame = 0; frame < 2; ++frame)
		{
			ctx.frameIndex = static_cast<uint32_t>(frame);
			executeFrame();
			EXPECT_EQ(producer.m_records.load(), frame + 1);
			EXPECT_EQ(consumer.m_records.load(), frame + 1);
			EXPECT_EQ(executorCalls, frame + 1);
			EXPECT_EQ(sourceColor.State(), ImageState::TransferSrc);
			EXPECT_EQ(sourceMask.State(), ImageState::TransferSrc);
			EXPECT_EQ(outputColor.State(), ImageState::ColorShaderRead);
			EXPECT_EQ(outputCounts.State(), ImageState::ColorShaderRead);
		}

		const vk::DeviceSize colorBytes = 16u * 16u * 8u;
		const vk::DeviceSize maskBytes = 16u * 16u * 1u;
		const vk::DeviceSize countsBytes = 16u * 16u * 4u;
		const auto colorInBuffer = cache.AcquireNeuralBuffer(
			"NeuralPass::Input::color", colorBytes, kCpuSelection);
		const auto maskInBuffer = cache.AcquireNeuralBuffer(
			"NeuralPass::Input::mask", maskBytes, kCpuSelection);
		const auto colorOutBuffer = cache.AcquireNeuralBuffer(
			"NeuralPass::Output::outColor", colorBytes, kCpuSelection);
		const auto countsOutBuffer = cache.AcquireNeuralBuffer(
			"NeuralPass::Output::outCounts", countsBytes, kCpuSelection);
		ASSERT_NE(colorInBuffer, nullptr);
		ASSERT_NE(maskInBuffer, nullptr);
		ASSERT_NE(colorOutBuffer, nullptr);
		ASSERT_NE(countsOutBuffer, nullptr);
		EXPECT_EQ(colorInBuffer->ByteSize(), colorBytes);
		EXPECT_EQ(maskInBuffer->ByteSize(), maskBytes);
		EXPECT_EQ(colorOutBuffer->ByteSize(), colorBytes);
		EXPECT_EQ(countsOutBuffer->ByteSize(), countsBytes);
		EXPECT_EQ(colorInBuffer->View().kind, bridge::ExternalMemoryKind::HostPointer);
		EXPECT_EQ(maskInBuffer->View().kind, bridge::ExternalMemoryKind::HostPointer);
		EXPECT_EQ(colorOutBuffer->View().kind, bridge::ExternalMemoryKind::HostPointer);
		EXPECT_EQ(countsOutBuffer->View().kind, bridge::ExternalMemoryKind::HostPointer);
		ASSERT_EQ(lastInputs.size(), 2u);
		ASSERT_EQ(lastOutputs.size(), 2u);
		EXPECT_EQ(lastInputs[0].view.nativeHandle, colorInBuffer->View().nativeHandle);
		EXPECT_EQ(lastInputs[0].view.allocationSize, colorInBuffer->View().allocationSize);
		EXPECT_EQ(lastInputs[1].view.nativeHandle, maskInBuffer->View().nativeHandle);
		EXPECT_EQ(lastInputs[1].view.allocationSize, maskInBuffer->View().allocationSize);
		EXPECT_EQ(lastOutputs[0].view.nativeHandle, colorOutBuffer->View().nativeHandle);
		EXPECT_EQ(lastOutputs[0].view.allocationSize, colorOutBuffer->View().allocationSize);
		EXPECT_EQ(lastOutputs[1].view.nativeHandle, countsOutBuffer->View().nativeHandle);
		EXPECT_EQ(lastOutputs[1].view.allocationSize, countsOutBuffer->View().allocationSize);

		const size_t neuralIndex = PlanIndex(graph.ExecutionPlan(), "neural");
		ASSERT_NE(neuralIndex, static_cast<size_t>(-1));
		const GraphBarrierPlan& plan = graph.LastBarrierPlan();
		ASSERT_EQ(plan.nodes.size(), 3u);
		const GraphNodeBarrierPlan& nodePlan = plan.nodes[neuralIndex];
		ASSERT_EQ(nodePlan.neuralReadBefore.images.size(), 2u);
		EXPECT_EQ(nodePlan.neuralReadBefore.images[0].image, &sourceColor);
		EXPECT_EQ(nodePlan.neuralReadBefore.images[0].before, ImageState::ShaderWrite);
		EXPECT_EQ(nodePlan.neuralReadBefore.images[0].after, ImageState::TransferSrc);
		EXPECT_EQ(nodePlan.neuralReadBefore.images[1].image, &sourceMask);
		EXPECT_EQ(nodePlan.neuralReadBefore.images[1].before, ImageState::ShaderWrite);
		EXPECT_EQ(nodePlan.neuralReadBefore.images[1].after, ImageState::TransferSrc);
		ASSERT_EQ(nodePlan.neuralWriteBefore.images.size(), 2u);
		EXPECT_EQ(nodePlan.neuralWriteBefore.images[0].image, &outputColor);
		EXPECT_EQ(nodePlan.neuralWriteBefore.images[0].before, ImageState::ColorShaderRead);
		EXPECT_EQ(nodePlan.neuralWriteBefore.images[0].after, ImageState::TransferDst);
		EXPECT_EQ(nodePlan.neuralWriteBefore.images[1].image, &outputCounts);
		EXPECT_EQ(nodePlan.neuralWriteBefore.images[1].before, ImageState::ColorShaderRead);
		EXPECT_EQ(nodePlan.neuralWriteBefore.images[1].after, ImageState::TransferDst);
		EXPECT_TRUE(nodePlan.neuralReadAfter.images.empty());
		EXPECT_TRUE(nodePlan.neuralWriteAfter.images.empty());
		ExpectNoBufferOps(plan);
		EXPECT_EQ(plan.finalImageStates.at(&sourceColor), ImageState::TransferSrc);
		EXPECT_EQ(plan.finalImageStates.at(&sourceMask), ImageState::TransferSrc);
		EXPECT_EQ(plan.finalImageStates.at(&outputColor), ImageState::ColorShaderRead);
		EXPECT_EQ(plan.finalImageStates.at(&outputCounts), ImageState::ColorShaderRead);
	};
	runMode(false);
	runMode(true);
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
	std::vector<bridge::ExternalMemoryView> inputViews;
	std::vector<bridge::ExternalMemoryView> outputViews;
	render::NeuralPassExecutor executor;
	executor.run = [&](const render::NeuralPassRequest& request)
	{
		++executorCalls;
		ASSERT_EQ(request.inputs.size(), 1u);
		ASSERT_EQ(request.outputs.size(), 1u);
		EXPECT_EQ(request.inputs[0].name, "image");
		EXPECT_EQ(request.inputs[0].kind, render::NeuralBindingKind::Image);
		EXPECT_EQ(request.inputs[0].view.kind, bridge::ExternalMemoryKind::HostPointer);
		EXPECT_EQ(request.inputs[0].modelDType, "float16");
		EXPECT_EQ(request.inputs[0].tensor.dtype, bridge::DType::Float16);
		EXPECT_EQ(request.inputs[0].tensor.shape,
		          (std::vector<int64_t>{16, 16, 4}));
		EXPECT_EQ(request.outputs[0].name, "outputImage");
		EXPECT_EQ(request.outputs[0].view.kind, bridge::ExternalMemoryKind::HostPointer);
		EXPECT_EQ(request.outputs[0].modelDType, "float16");
		EXPECT_EQ(request.outputs[0].tensor.dtype, bridge::DType::Float16);
		EXPECT_EQ(request.outputs[0].tensor.shape,
		          (std::vector<int64_t>{16, 16, 4}));
		inputViews.push_back(request.inputs[0].view);
		outputViews.push_back(request.outputs[0].view);
	};
	const RenderGraph::NeuralExecution neuralExecution =
		MakeCpuNeuralExecution(*m_device, *m_queue, executor);
	const auto executeFrame = [&]()
	{
		auto& cmd = BeginCmd();
		graph.Execute(*cmd, cache, ctx, profiler, profile, &neuralExecution);
		EndSubmitWait(cmd);
	};
	const vk::DeviceSize imageBytes = 16u * 16u * 8u;
	const size_t neuralIndex = PlanIndex(graph.ExecutionPlan(), "neural");
	ASSERT_NE(neuralIndex, static_cast<size_t>(-1));

	executeFrame();
	EXPECT_EQ(producer.m_records.load(), 1);
	EXPECT_EQ(consumer.m_records.load(), 1);
	EXPECT_EQ(executorCalls, 1);
	EXPECT_EQ(source.State(), ImageState::TransferSrc);
	EXPECT_EQ(output.State(), ImageState::ColorShaderRead);

	const auto inputBinding = cache.AcquireNeuralBuffer(
		"NeuralPass::Input::image", imageBytes, kCpuSelection);
	const auto outputBinding = cache.AcquireNeuralBuffer(
		"NeuralPass::Output::outputImage", imageBytes, kCpuSelection);
	ASSERT_NE(inputBinding, nullptr);
	ASSERT_NE(outputBinding, nullptr);
	EXPECT_EQ(inputBinding->ByteSize(), imageBytes);
	EXPECT_EQ(outputBinding->ByteSize(), imageBytes);
	EXPECT_EQ(inputBinding->View().kind, bridge::ExternalMemoryKind::HostPointer);
	EXPECT_EQ(outputBinding->View().kind, bridge::ExternalMemoryKind::HostPointer);
	ASSERT_EQ(inputViews.size(), 1u);
	ASSERT_EQ(outputViews.size(), 1u);
	EXPECT_EQ(inputViews[0].nativeHandle, inputBinding->View().nativeHandle);
	EXPECT_EQ(inputViews[0].allocationSize, inputBinding->View().allocationSize);
	EXPECT_EQ(outputViews[0].nativeHandle, outputBinding->View().nativeHandle);
	EXPECT_EQ(outputViews[0].allocationSize, outputBinding->View().allocationSize);

	{
		const GraphBarrierPlan& plan = graph.LastBarrierPlan();
		ASSERT_EQ(plan.nodes.size(), 3u);
		const GraphNodeBarrierPlan& nodePlan = plan.nodes[neuralIndex];
		ASSERT_EQ(nodePlan.neuralReadBefore.images.size(), 1u);
		EXPECT_EQ(nodePlan.neuralReadBefore.images[0].image, &source);
		EXPECT_EQ(nodePlan.neuralReadBefore.images[0].before, ImageState::ShaderWrite);
		EXPECT_EQ(nodePlan.neuralReadBefore.images[0].after, ImageState::TransferSrc);
		ASSERT_EQ(nodePlan.neuralWriteBefore.images.size(), 1u);
		EXPECT_EQ(nodePlan.neuralWriteBefore.images[0].image, &output);
		EXPECT_EQ(nodePlan.neuralWriteBefore.images[0].before, ImageState::Undefined);
		EXPECT_EQ(nodePlan.neuralWriteBefore.images[0].after, ImageState::TransferDst);
		EXPECT_TRUE(nodePlan.neuralReadAfter.images.empty());
		EXPECT_TRUE(nodePlan.neuralWriteAfter.images.empty());
		ExpectNoBufferOps(plan);
		EXPECT_EQ(plan.finalImageStates.at(&source), ImageState::TransferSrc);
		EXPECT_EQ(plan.finalImageStates.at(&output), ImageState::ColorShaderRead);
	}

	ctx.frameIndex = 1;
	executeFrame();
	EXPECT_EQ(producer.m_records.load(), 2);
	EXPECT_EQ(consumer.m_records.load(), 2);
	EXPECT_EQ(executorCalls, 2);
	EXPECT_EQ(source.State(), ImageState::TransferSrc);
	EXPECT_EQ(output.State(), ImageState::ColorShaderRead);

	const auto secondInputBinding = cache.AcquireNeuralBuffer(
		"NeuralPass::Input::image", imageBytes, kCpuSelection);
	const auto secondOutputBinding = cache.AcquireNeuralBuffer(
		"NeuralPass::Output::outputImage", imageBytes, kCpuSelection);
	ASSERT_NE(secondInputBinding, nullptr);
	ASSERT_NE(secondOutputBinding, nullptr);
	EXPECT_EQ(secondInputBinding.get(), inputBinding.get());
	EXPECT_EQ(secondInputBinding->Generation(), inputBinding->Generation());
	EXPECT_EQ(secondOutputBinding.get(), outputBinding.get());
	EXPECT_EQ(secondOutputBinding->Generation(), outputBinding->Generation());
	ASSERT_EQ(inputViews.size(), 2u);
	ASSERT_EQ(outputViews.size(), 2u);
	EXPECT_EQ(inputViews[1].nativeHandle, inputViews[0].nativeHandle);
	EXPECT_EQ(inputViews[1].allocationSize, inputViews[0].allocationSize);
	EXPECT_EQ(outputViews[1].nativeHandle, outputViews[0].nativeHandle);
	EXPECT_EQ(outputViews[1].allocationSize, outputViews[0].allocationSize);
	EXPECT_EQ(inputViews[1].nativeHandle, secondInputBinding->View().nativeHandle);
	EXPECT_EQ(outputViews[1].nativeHandle, secondOutputBinding->View().nativeHandle);

	{
		const GraphBarrierPlan& plan = graph.LastBarrierPlan();
		ASSERT_EQ(plan.nodes.size(), 3u);
		const GraphNodeBarrierPlan& nodePlan = plan.nodes[neuralIndex];
		ASSERT_EQ(nodePlan.neuralReadBefore.images.size(), 1u);
		EXPECT_EQ(nodePlan.neuralReadBefore.images[0].image, &source);
		EXPECT_EQ(nodePlan.neuralReadBefore.images[0].before, ImageState::ShaderWrite);
		EXPECT_EQ(nodePlan.neuralReadBefore.images[0].after, ImageState::TransferSrc);
		ASSERT_EQ(nodePlan.neuralWriteBefore.images.size(), 1u);
		EXPECT_EQ(nodePlan.neuralWriteBefore.images[0].image, &output);
		EXPECT_EQ(nodePlan.neuralWriteBefore.images[0].before, ImageState::ColorShaderRead);
		EXPECT_EQ(nodePlan.neuralWriteBefore.images[0].after, ImageState::TransferDst);
		EXPECT_TRUE(nodePlan.neuralReadAfter.images.empty());
		EXPECT_TRUE(nodePlan.neuralWriteAfter.images.empty());
		ExpectNoBufferOps(plan);
		EXPECT_EQ(plan.finalImageStates.at(&source), ImageState::TransferSrc);
		EXPECT_EQ(plan.finalImageStates.at(&output), ImageState::ColorShaderRead);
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
	std::vector<bridge::ExternalMemoryView> inputViews;
	std::vector<bridge::ExternalMemoryView> outputViews;
	render::NeuralPassExecutor executor;
	executor.run = [&](const render::NeuralPassRequest& request)
	{
		++executorCalls;
		ASSERT_EQ(request.inputs.size(), 1u);
		ASSERT_EQ(request.outputs.size(), 1u);
		EXPECT_EQ(request.inputs[0].view.kind, bridge::ExternalMemoryKind::HostPointer);
		EXPECT_EQ(request.outputs[0].view.kind, bridge::ExternalMemoryKind::HostPointer);
		inputViews.push_back(request.inputs[0].view);
		outputViews.push_back(request.outputs[0].view);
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
	const vk::DeviceSize imageBytes = 16u * 16u * 8u;
	const size_t neuralIndex = PlanIndex(graph.ExecutionPlan(), "neural");
	ASSERT_NE(neuralIndex, static_cast<size_t>(-1));

	std::shared_ptr<bridge::ExternalBuffer> inputBinding;
	std::shared_ptr<bridge::ExternalBuffer> outputBinding;
	for (int frame = 0; frame < 2; ++frame)
	{
		ctx.frameIndex = static_cast<uint32_t>(frame);
		executeFrame();
		EXPECT_EQ(producer.m_records.load(), frame + 1);
		EXPECT_EQ(consumer.m_records.load(), frame + 1);
		EXPECT_EQ(executorCalls, frame + 1);
		EXPECT_EQ(source.State(), ImageState::TransferSrc);
		EXPECT_EQ(output.State(), ImageState::ColorShaderRead);
		const auto frameInput = cache.AcquireNeuralBuffer(
			"NeuralPass::Input::image", imageBytes, kCpuSelection);
		const auto frameOutput = cache.AcquireNeuralBuffer(
			"NeuralPass::Output::outputImage", imageBytes, kCpuSelection);
		ASSERT_NE(frameInput, nullptr);
		ASSERT_NE(frameOutput, nullptr);
		EXPECT_EQ(frameInput->ByteSize(), imageBytes);
		EXPECT_EQ(frameOutput->ByteSize(), imageBytes);
		if (frame == 0)
		{
			inputBinding = frameInput;
			outputBinding = frameOutput;
		}
		else
		{
			ASSERT_NE(inputBinding, nullptr);
			ASSERT_NE(outputBinding, nullptr);
			EXPECT_EQ(frameInput.get(), inputBinding.get());
			EXPECT_EQ(frameInput->Generation(), inputBinding->Generation());
			EXPECT_EQ(frameOutput.get(), outputBinding.get());
			EXPECT_EQ(frameOutput->Generation(), outputBinding->Generation());
		}
	}
	ASSERT_NE(inputBinding, nullptr);
	ASSERT_NE(outputBinding, nullptr);
	ASSERT_EQ(inputViews.size(), 2u);
	ASSERT_EQ(outputViews.size(), 2u);
	EXPECT_EQ(inputViews[0].nativeHandle, inputViews[1].nativeHandle);
	EXPECT_EQ(inputViews[0].allocationSize, inputViews[1].allocationSize);
	EXPECT_EQ(outputViews[0].nativeHandle, outputViews[1].nativeHandle);
	EXPECT_EQ(outputViews[0].allocationSize, outputViews[1].allocationSize);
	EXPECT_EQ(inputViews[0].nativeHandle, inputBinding->View().nativeHandle);
	EXPECT_EQ(outputViews[0].nativeHandle, outputBinding->View().nativeHandle);

	const GraphBarrierPlan& plan = graph.LastBarrierPlan();
	ASSERT_EQ(plan.nodes.size(), 3u);
	const GraphNodeBarrierPlan& nodePlan = plan.nodes[neuralIndex];
	ASSERT_EQ(nodePlan.neuralReadBefore.images.size(), 1u);
	EXPECT_EQ(nodePlan.neuralReadBefore.images[0].image, &source);
	EXPECT_EQ(nodePlan.neuralReadBefore.images[0].before, ImageState::ShaderWrite);
	EXPECT_EQ(nodePlan.neuralReadBefore.images[0].after, ImageState::TransferSrc);
	ASSERT_EQ(nodePlan.neuralWriteBefore.images.size(), 1u);
	EXPECT_EQ(nodePlan.neuralWriteBefore.images[0].image, &output);
	EXPECT_EQ(nodePlan.neuralWriteBefore.images[0].before, ImageState::ColorShaderRead);
	EXPECT_EQ(nodePlan.neuralWriteBefore.images[0].after, ImageState::TransferDst);
	EXPECT_TRUE(nodePlan.neuralReadAfter.images.empty());
	EXPECT_TRUE(nodePlan.neuralWriteAfter.images.empty());
	ExpectNoBufferOps(plan);
	EXPECT_EQ(plan.finalImageStates.at(&source), ImageState::TransferSrc);
	EXPECT_EQ(plan.finalImageStates.at(&output), ImageState::ColorShaderRead);
}

TEST_F(NeuralPassAccessTest, InferenceFailureCancelsWithoutPassThrough)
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

	const vk::DeviceSize bufferSize =
		static_cast<vk::DeviceSize>(extent.width) * extent.height * 8;
	const auto preexistingOutput = cache.AcquireNeuralBuffer(
		"NeuralPass::Output::outputImage", bufferSize, kCpuSelection);
	ASSERT_NE(preexistingOutput, nullptr);
	ASSERT_EQ(preexistingOutput->View().kind, bridge::ExternalMemoryKind::HostPointer);
	ASSERT_NE(preexistingOutput->View().nativeHandle, 0u);
	std::uint8_t* sentinelBytes = MutableViewBytes(preexistingOutput->View());
	ASSERT_NE(sentinelBytes, nullptr);
	std::memset(sentinelBytes, 0xAB, static_cast<std::size_t>(bufferSize));

	RenderContext ctx;
	ctx.width = extent.width;
	ctx.height = extent.height;
	ctx.frameIndex = 0;
	GPUProfiler profiler;
	FrameProfile profile;
	int executorCalls = 0;
	render::NeuralPassExecutor executor;
	executor.run = [&](const render::NeuralPassRequest&)
	{
		++executorCalls;
		throw std::runtime_error("synthetic CPU inference failure");
	};
	const RenderGraph::NeuralExecution neuralExecution =
		MakeCpuNeuralExecution(*m_device, *m_queue, executor);

	auto& cmd = BeginCmd();
	EXPECT_THROW(graph.Execute(*cmd, cache, ctx, profiler, profile, &neuralExecution),
	             std::runtime_error);
	cmd.reset();

	EXPECT_EQ(executorCalls, 1);
	EXPECT_EQ(producer.m_records.load(), 1);
	EXPECT_EQ(consumer.m_records.load(), 0);
	// The read half was submitted and waited before inference failed, so its
	// planned transition is committed while the unsubmitted write half stays out.
	EXPECT_EQ(source.State(), ImageState::TransferSrc);
	EXPECT_EQ(output.State(), ImageState::Undefined);

	const std::uint8_t* outputBytes = ViewBytes(preexistingOutput->View());
	ASSERT_NE(outputBytes, nullptr);
	bool untouched = true;
	for (vk::DeviceSize index = 0; index < bufferSize; ++index)
	{
		if (outputBytes[index] != 0xAB)
		{
			untouched = false;
			break;
		}
	}
	EXPECT_TRUE(untouched) << "failed inference must not copy bytes into the output";

	executor.run = [&](const render::NeuralPassRequest& request)
	{
		++executorCalls;
		ASSERT_EQ(request.outputs.size(), 1u);
		ASSERT_EQ(request.outputs[0].view.kind, bridge::ExternalMemoryKind::HostPointer);
		auto* outputData = reinterpret_cast<std::uint16_t*>(
			static_cast<std::uintptr_t>(request.outputs[0].view.nativeHandle));
		ASSERT_NE(outputData, nullptr);
		const std::size_t halfCount = static_cast<std::size_t>(bufferSize / 2);
		for (std::size_t index = 0; index < halfCount; ++index)
			outputData[index] = 0x3C00;
	};
	ctx.frameIndex = 1;
	auto& nextCmd = BeginCmd();
	graph.Execute(*nextCmd, cache, ctx, profiler, profile, &neuralExecution);
	EndSubmitWait(nextCmd);
	EXPECT_EQ(executorCalls, 2);
	EXPECT_EQ(producer.m_records.load(), 2);
	EXPECT_EQ(consumer.m_records.load(), 1);
	EXPECT_EQ(source.State(), ImageState::TransferSrc);
	EXPECT_EQ(output.State(), ImageState::ColorShaderRead);

	const std::vector<uint8_t> pixel = output.PickPixel(
		*m_device, PhysicalDevice(), *m_queue, m_graphicsQueueFamily, 0, 0);
	ASSERT_EQ(pixel.size(), 8u);
	for (uint32_t channel = 0; channel < 4; ++channel)
	{
		EXPECT_EQ(pixel[channel * 2], 0x00);
		EXPECT_EQ(pixel[channel * 2 + 1], 0x3C);
	}
}

TEST_F(NeuralPassAccessTest, NeuralBufferInputsSuppressStaticPassBufferAccess)
{
	if (!m_hasVulkan)
		GTEST_SKIP() << "No Vulkan-capable GPU found.";

	NeuralManifest manifest;
	manifest.inputs.push_back(NeuralBufferPort("weights"));
	manifest.outputs.push_back(NeuralImagePort("outColor", GraphFormat::Rgba16f,
	                                           GraphUsage::StorageSampled, "float16", true));
	const std::shared_ptr<ShaderGPU> shader = MakeNeuralTestShader(*m_device, manifest);
	NeuralPass neural(shader);
	RenderGraph graph;
	auto* lightingData = graph.AddDataSource("LightingData", "lights");
	auto* neuralNode = graph.AddPass(&neural, NeuralPassPorts(manifest), {}, "neural");
	ASSERT_NE(neuralNode, nullptr);
	ASSERT_TRUE(graph.Connect(lightingData, "pointLights", neuralNode, "weights"));
	ASSERT_NO_THROW(graph.Compile());

	const RenderPlanNode* entry = graph.ExecutionPlan().FindNode("neural");
	ASSERT_NE(entry, nullptr);
	EXPECT_TRUE(entry->buffers.empty())
		<< "NeuralPass buffer inputs must not get a duplicate static ShaderRead access";
}

TEST_F(NeuralPassAccessTest, BufferInputsCopyNormalLightingSsboThroughBridge)
{
	if (!m_hasVulkan)
		GTEST_SKIP() << "No Vulkan-capable GPU found.";

	const NeuralManifest manifest = LightingBufferManifest();
	const std::shared_ptr<ShaderGPU> shader = MakeNeuralTestShader(*m_device, manifest);
	PortPass producer("ProducerPass");
	NeuralPass neural(shader);
	PortPass consumer("ConsumerPass");
	RenderGraph graph;
	BuildLightingBufferGraph(graph, producer, neural, consumer, manifest);

	RenderCache cache(*m_device, PhysicalDevice());
	auto lightingCache = std::make_unique<LightingCache>(
		*m_device, PhysicalDevice(), *m_queue, m_graphicsQueueFamily);
	LightingCache* lighting = lightingCache.get();
	cache.SetLightingCache(std::move(lightingCache));

	std::vector<PointLightStruct> points(2);
	points[0].power = 3.5f;
	points[0].radius = 1.25f;
	points[0].shadowMapIndex = -1;
	points[1].power = 7.5f;
	points[1].radius = 2.75f;
	points[1].shadowMapIndex = -1;
	std::vector<SpotLightStruct> spots(1);
	spots[0].power = 9.0f;
	spots[0].radius = 4.5f;
	spots[0].shadowMapIndex = -1;
	lighting->UpdatePointLights(points);
	lighting->UpdateSpotLights(spots);

	const Buffer* const pointBuffer = lighting->GetPointLightSSBO();
	const Buffer* const spotBuffer = lighting->GetSpotLightSSBO();
	ASSERT_NE(pointBuffer, nullptr);
	ASSERT_NE(spotBuffer, nullptr);
	EXPECT_EQ(pointBuffer->State(), BufferState::TransferDst);
	EXPECT_EQ(spotBuffer->State(), BufferState::TransferDst);

	cache.PlanResource("producer/image", StorageTag());
	cache.PlanResource("neural/outputImage", StorageTag());
	const vk::Extent2D extent{16, 16};
	Image& source = cache.GetResource("producer/image", extent);
	ClearToColor(source);
	Image& output = cache.GetResource("neural/outputImage", extent);

	RenderContext ctx;
	ctx.width = extent.width;
	ctx.height = extent.height;
	ctx.frameIndex = 0;
	GPUProfiler profiler;
	FrameProfile profile;

	int executorCalls = 0;
	std::vector<render::NeuralInputBinding> inputs;
	std::vector<render::NeuralOutputBinding> outputs;
	render::NeuralPassExecutor executor;
	executor.run = [&](const render::NeuralPassRequest& request)
	{
		++executorCalls;
		inputs = request.inputs;
		outputs = request.outputs;
		ASSERT_EQ(request.inputs.size(), 3u);
		ASSERT_EQ(request.inputs[1].name, "points");
		EXPECT_EQ(request.inputs[1].view.kind, bridge::ExternalMemoryKind::HostPointer);
		const auto* pointData = reinterpret_cast<const PointLightStruct*>(
			static_cast<std::uintptr_t>(request.inputs[1].view.nativeHandle));
		ASSERT_NE(pointData, nullptr);
		EXPECT_FLOAT_EQ(pointData[0].power, 3.5f);
		EXPECT_FLOAT_EQ(pointData[0].radius, 1.25f);
		EXPECT_FLOAT_EQ(pointData[1].power, 7.5f);
		EXPECT_FLOAT_EQ(pointData[1].radius, 2.75f);
		ASSERT_EQ(request.inputs[2].name, "spots");
		EXPECT_EQ(request.inputs[2].view.kind, bridge::ExternalMemoryKind::HostPointer);
		const auto* spotData = reinterpret_cast<const SpotLightStruct*>(
			static_cast<std::uintptr_t>(request.inputs[2].view.nativeHandle));
		ASSERT_NE(spotData, nullptr);
		EXPECT_FLOAT_EQ(spotData[0].power, 9.0f);
		EXPECT_FLOAT_EQ(spotData[0].radius, 4.5f);
	};
	const RenderGraph::NeuralExecution neuralExecution =
		MakeCpuNeuralExecution(*m_device, *m_queue, executor);

	auto& cmd = BeginCmd();
	graph.Execute(*cmd, cache, ctx, profiler, profile, &neuralExecution);
	EndSubmitWait(cmd);

	ASSERT_EQ(executorCalls, 1);
	EXPECT_EQ(producer.m_records.load(), 1);
	EXPECT_EQ(consumer.m_records.load(), 1);
	EXPECT_EQ(source.State(), ImageState::TransferSrc);
	EXPECT_EQ(output.State(), ImageState::ColorShaderRead);
	EXPECT_EQ(pointBuffer->State(), BufferState::TransferSrc);
	EXPECT_EQ(spotBuffer->State(), BufferState::TransferSrc);

	ASSERT_EQ(inputs.size(), 3u);
	ExpectNeuralRequestImage(inputs[0], "image", "float16",
	                         bridge::DType::Float16, {16, 16, 4});
	EXPECT_EQ(inputs[1].name, "points");
	EXPECT_EQ(inputs[1].kind, render::NeuralBindingKind::Buffer);
	EXPECT_EQ(inputs[1].modelDType, "float32");
	EXPECT_EQ(inputs[1].tensor.dtype, bridge::DType::Float32);
	EXPECT_EQ(inputs[1].tensor.shape, (std::vector<int64_t>{2, 12}));
	EXPECT_EQ(inputs[2].name, "spots");
	EXPECT_EQ(inputs[2].kind, render::NeuralBindingKind::Buffer);
	EXPECT_EQ(inputs[2].modelDType, "float32");
	EXPECT_EQ(inputs[2].tensor.dtype, bridge::DType::Float32);
	EXPECT_EQ(inputs[2].tensor.shape, (std::vector<int64_t>{1, 16}));
	ASSERT_EQ(outputs.size(), 1u);
	ExpectNeuralRequestOutput(outputs[0], "outputImage", "float16",
	                          bridge::DType::Float16, {16, 16, 4});

	const vk::DeviceSize pointBytes = 2u * sizeof(PointLightStruct);
	const vk::DeviceSize spotBytes = 1u * sizeof(SpotLightStruct);
	const auto pointBridge = cache.AcquireNeuralBuffer(
		"NeuralPass::Buffer::points", pointBytes, kCpuSelection);
	const auto spotBridge = cache.AcquireNeuralBuffer(
		"NeuralPass::Buffer::spots", spotBytes, kCpuSelection);
	ASSERT_NE(pointBridge, nullptr);
	ASSERT_NE(spotBridge, nullptr);
	EXPECT_EQ(pointBridge->ByteSize(), pointBytes);
	EXPECT_EQ(spotBridge->ByteSize(), spotBytes);
	EXPECT_EQ(pointBridge->View().nativeHandle, inputs[1].view.nativeHandle);
	EXPECT_EQ(pointBridge->View().allocationSize, inputs[1].view.allocationSize);
	EXPECT_EQ(spotBridge->View().nativeHandle, inputs[2].view.nativeHandle);
	EXPECT_EQ(spotBridge->View().allocationSize, inputs[2].view.allocationSize);
	const auto colorBridge = cache.AcquireNeuralBuffer(
		"NeuralPass::Input::image", 16u * 16u * 8u, kCpuSelection);
	const auto outputBridge = cache.AcquireNeuralBuffer(
		"NeuralPass::Output::outputImage", 16u * 16u * 8u, kCpuSelection);
	ASSERT_NE(colorBridge, nullptr);
	ASSERT_NE(outputBridge, nullptr);
	EXPECT_EQ(colorBridge->View().nativeHandle, inputs[0].view.nativeHandle);
	EXPECT_EQ(outputBridge->View().nativeHandle, outputs[0].view.nativeHandle);

	const RenderPlanNode* entry = graph.ExecutionPlan().FindNode("neural");
	ASSERT_NE(entry, nullptr);
	EXPECT_TRUE(entry->buffers.empty())
		<< "NeuralPass buffer inputs must not get a duplicate static ShaderRead access";

	const size_t neuralIndex = PlanIndex(graph.ExecutionPlan(), "neural");
	ASSERT_NE(neuralIndex, static_cast<size_t>(-1));
	const GraphBarrierPlan& plan = graph.LastBarrierPlan();
	ASSERT_EQ(plan.nodes.size(), 3u);
	const GraphNodeBarrierPlan& nodePlan = plan.nodes[neuralIndex];
	ASSERT_EQ(nodePlan.neuralReadBefore.buffers.size(), 2u);
	EXPECT_EQ(nodePlan.neuralReadBefore.buffers[0].buffer, pointBuffer);
	EXPECT_EQ(nodePlan.neuralReadBefore.buffers[0].before, BufferState::TransferDst);
	EXPECT_EQ(nodePlan.neuralReadBefore.buffers[0].after, BufferState::TransferSrc);
	EXPECT_EQ(nodePlan.neuralReadBefore.buffers[1].buffer, spotBuffer);
	EXPECT_EQ(nodePlan.neuralReadBefore.buffers[1].before, BufferState::TransferDst);
	EXPECT_EQ(nodePlan.neuralReadBefore.buffers[1].after, BufferState::TransferSrc);
	EXPECT_TRUE(nodePlan.neuralReadAfter.buffers.empty());
	EXPECT_TRUE(nodePlan.neuralWriteBefore.buffers.empty());
	EXPECT_TRUE(nodePlan.neuralWriteAfter.buffers.empty());
	for (const GraphNodeBarrierPlan& node : plan.nodes)
	{
		EXPECT_TRUE(node.passBefore.buffers.empty());
		EXPECT_TRUE(node.passAfter.buffers.empty());
		EXPECT_TRUE(node.neuralReadAfter.buffers.empty());
		EXPECT_TRUE(node.neuralWriteBefore.buffers.empty());
		EXPECT_TRUE(node.neuralWriteAfter.buffers.empty());
	}
	ASSERT_EQ(plan.finalBufferStates.size(), 2u);
	EXPECT_EQ(plan.finalBufferStates.at(const_cast<Buffer*>(pointBuffer)),
	          BufferState::TransferSrc);
	EXPECT_EQ(plan.finalBufferStates.at(const_cast<Buffer*>(spotBuffer)),
	          BufferState::TransferSrc);
}

TEST_F(NeuralPassAccessTest, BufferInputsRejectInvalidShapeAndRange)
{
	if (!m_hasVulkan)
		GTEST_SKIP() << "No Vulkan-capable GPU found.";

	RenderCache cache(*m_device, PhysicalDevice());
	RenderContext ctx;
	ctx.width = 8;
	ctx.height = 8;
	ctx.frameIndex = 0;
	CPUBuffer buffer(*m_device, PhysicalDevice(), sizeof(PointLightStruct),
	                 vk::BufferUsageFlagBits::eStorageBuffer, "NeuralBufferErrorTest");
	const vk::DescriptorBufferInfo info =
		buffer.GetDescriptorInfo(0, sizeof(PointLightStruct));

	const auto makeManifest = [](std::vector<NeuralDimension> shape,
	                             std::string dtype = "float32")
	{
		NeuralManifest manifest;
		manifest.inputs.push_back(NeuralBufferPort(
			"points", "StorageBuffer", std::move(dtype), std::move(shape)));
		manifest.outputs.push_back(NeuralImagePort(
			"outputImage", GraphFormat::Rgba16f, GraphUsage::StorageSampled, "float16", true));
		return manifest;
	};
	const auto expectPrepareError = [&](NeuralManifest manifest,
	                                    PassResources resources,
	                                    const std::string& expected)
	{
		const std::shared_ptr<ShaderGPU> shader =
			MakeNeuralTestShader(*m_device, std::move(manifest));
		NeuralPass pass(shader);
		PassFrame frame{cache, ctx, std::move(resources), 0};
		try
		{
			pass.PrepareGraphFrame(frame);
			FAIL() << "expected buffer prepare error containing '" << expected << "'";
		}
		catch (const std::runtime_error& error)
		{
			const std::string message = error.what();
			EXPECT_NE(message.find(expected), std::string::npos) << message;
		}
	};

	{
		PassResources resources;
		expectPrepareError(makeManifest({std::string("N"), std::int64_t{12}}),
		                   std::move(resources),
		                   "requires connected buffer input 'points'");
	}
	{
		PassResources resources;
		resources.SetInputBuffer("points", info, nullptr);
		expectPrepareError(makeManifest({std::string("N"), std::int64_t{12}}),
		                   std::move(resources),
		                   "requires a tracked data-node buffer resource");
	}
	{
		PassResources resources;
		resources.SetInputBuffer("points", vk::DescriptorBufferInfo{}, &buffer);
		expectPrepareError(makeManifest({std::string("N"), std::int64_t{12}}),
		                   std::move(resources),
		                   "has no buffer descriptor");
	}
	{
		PassResources resources;
		resources.SetInputBuffer("points", buffer.GetDescriptorInfo(0, 0), &buffer);
		expectPrepareError(makeManifest({std::string("N"), std::int64_t{12}}),
		                   std::move(resources),
		                   "zero logical bytes");
	}
	{
		vk::DescriptorBufferInfo offsetInfo = info;
		offsetInfo.offset = buffer.size() + 1;
		PassResources resources;
		resources.SetInputBuffer("points", offsetInfo, &buffer);
		expectPrepareError(makeManifest({std::string("N"), std::int64_t{12}}),
		                   std::move(resources),
		                   "descriptor offset exceeds its buffer size");
	}
	{
		vk::DescriptorBufferInfo rangeInfo = info;
		rangeInfo.range = buffer.size() + 4;
		PassResources resources;
		resources.SetInputBuffer("points", rangeInfo, &buffer);
		expectPrepareError(makeManifest({std::string("N"), std::int64_t{12}}),
		                   std::move(resources),
		                   "descriptor range exceeds its buffer size");
	}
	{
		PassResources resources;
		resources.SetInputBuffer("points", info, &buffer);
		expectPrepareError(makeManifest({std::string("N"), std::int64_t{16}}),
		                   std::move(resources),
		                   "not divisible");
	}
	{
		PassResources resources;
		resources.SetInputBuffer("points", info, &buffer);
		expectPrepareError(makeManifest({std::int64_t{2}, std::int64_t{12}}),
		                   std::move(resources),
		                   "does not match its shape");
	}
	{
		PassResources resources;
		resources.SetInputBuffer("points", info, &buffer);
		expectPrepareError(makeManifest({std::string("N"), std::string("M")}),
		                   std::move(resources),
		                   "single dynamic symbol");
	}
	{
		PassResources resources;
		resources.SetInputBuffer("points", info, &buffer);
		expectPrepareError(makeManifest({std::string("N"), std::int64_t{0}}),
		                   std::move(resources),
		                   "shape dimensions must be positive");
	}
	{
		PassResources resources;
		resources.SetInputBuffer("points", info, &buffer);
		expectPrepareError(makeManifest({std::string("N"), std::int64_t{12}}, "int8"),
		                   std::move(resources),
		                   "unsupported dtype");
	}
}

TEST_F(NeuralPassAccessTest, BufferInputsRejectEmptyLightingSource)
{
	if (!m_hasVulkan)
		GTEST_SKIP() << "No Vulkan-capable GPU found.";

	const NeuralManifest manifest = LightingPointsManifest();
	const std::shared_ptr<ShaderGPU> shader = MakeNeuralTestShader(*m_device, manifest);
	NeuralPass neural(shader);
	RenderGraph graph;
	auto* lightingNode = graph.AddDataSource("LightingData", "lights");
	auto* neuralNode = graph.AddPass(&neural, NeuralPassPorts(manifest), {}, "neural");
	ASSERT_NE(lightingNode, nullptr);
	ASSERT_NE(neuralNode, nullptr);
	ASSERT_TRUE(graph.Connect(lightingNode, "pointLights", neuralNode, "points"));
	ASSERT_NO_THROW(graph.Compile());

	RenderCache cache(*m_device, PhysicalDevice());
	auto lightingCache = std::make_unique<LightingCache>(
		*m_device, PhysicalDevice(), *m_queue, m_graphicsQueueFamily);
	cache.SetLightingCache(std::move(lightingCache));
	cache.PlanResource("neural/outputImage", StorageTag());
	const vk::Extent2D extent{16, 16};
	Image& output = cache.GetResource("neural/outputImage", extent);
	(void)output;

	RenderContext ctx;
	ctx.width = extent.width;
	ctx.height = extent.height;
	ctx.frameIndex = 0;
	GPUProfiler profiler;
	FrameProfile profile;
	render::NeuralPassExecutor executor;
	executor.run = [](const render::NeuralPassRequest&)
	{
		FAIL() << "executor must not run for an empty lighting buffer";
	};
	const RenderGraph::NeuralExecution neuralExecution =
		MakeCpuNeuralExecution(*m_device, *m_queue, executor);

	auto& cmd = BeginCmd();
	try
	{
		graph.Execute(*cmd, cache, ctx, profiler, profile, &neuralExecution);
		FAIL() << "expected empty lighting data to be rejected";
	}
	catch (const std::runtime_error& error)
	{
		EXPECT_NE(std::string(error.what()).find("data output 'lights.pointLights' is unavailable"),
		          std::string::npos) << error.what();
	}
	cmd.reset();
}

TEST_F(NeuralPassAccessTest, CudaNeuralTransportCopiesThroughExportableBridgeBuffers)
{
	if (!m_hasVulkan)
		GTEST_SKIP() << "No Vulkan-capable GPU found.";

	neurus::test::ExportableDevice exportDevice;
	if (!exportDevice.Create(PhysicalDevice(), m_graphicsQueueFamily, true))
		GTEST_SKIP() << "Vulkan transport-buffer export with timeline semaphores is unsupported.";

	const NeuralManifest manifest = LightingPointsManifest();
	const std::shared_ptr<ShaderGPU> shader =
		MakeNeuralTestShader(*exportDevice.device, manifest);
	NeuralPass neural(shader);

	RenderCache cache(*exportDevice.device, PhysicalDevice());
	auto lightingCache = std::make_unique<LightingCache>(
		*exportDevice.device, PhysicalDevice(), *exportDevice.queue, m_graphicsQueueFamily);
	LightingCache* lighting = lightingCache.get();
	cache.SetLightingCache(std::move(lightingCache));

	std::vector<PointLightStruct> points(2);
	points[0].power = 1.5f;
	points[0].radius = 2.5f;
	points[0].shadowMapIndex = -1;
	points[1].power = 4.0f;
	points[1].radius = 5.0f;
	points[1].shadowMapIndex = -1;
	lighting->UpdatePointLights(points);

	const Buffer* const pointBuffer = lighting->GetPointLightSSBO();
	ASSERT_NE(pointBuffer, nullptr);
	EXPECT_EQ(pointBuffer->State(), BufferState::TransferDst);

	PortPass consumer("ConsumerPass");
	CPUPorts consumerPorts;
	consumerPorts.kind = "ConsumerPass";
	consumerPorts.ports = {
		{"inputImage", PortDirection::Input, "sampler2D", 0, 0},
	};
	RenderGraph graph;
	auto* lightingNode = graph.AddDataSource("LightingData", "lights");
	auto* neuralNode = graph.AddPass(&neural, NeuralPassPorts(manifest), {}, "neural");
	auto* consumerNode = graph.AddPass(&consumer, consumerPorts, {}, "consumer");
	ASSERT_NE(lightingNode, nullptr);
	ASSERT_NE(neuralNode, nullptr);
	ASSERT_NE(consumerNode, nullptr);
	ASSERT_TRUE(graph.Connect(lightingNode, "pointLights", neuralNode, "points"));
	ASSERT_TRUE(graph.Connect(neuralNode, "outputImage", consumerNode, "inputImage"));
	ASSERT_NO_THROW(graph.Compile());

	const RenderPlanNode* entry = graph.ExecutionPlan().FindNode("neural");
	ASSERT_NE(entry, nullptr);
	EXPECT_TRUE(entry->buffers.empty());

	cache.PlanResource("neural/outputImage", StorageTag());
	const vk::Extent2D extent{16, 16};
	Image& output = cache.GetResource("neural/outputImage", extent);

	RenderContext ctx;
	ctx.width = extent.width;
	ctx.height = extent.height;
	ctx.frameIndex = 0;
	GPUProfiler profiler;
	FrameProfile profile;

	int executorCalls = 0;
	std::vector<render::NeuralInputBinding> inputs;
	std::vector<render::NeuralOutputBinding> outputs;
	render::NeuralPassExecutor executor;
	executor.run = [&](const render::NeuralPassRequest& request)
	{
		++executorCalls;
		inputs = request.inputs;
		outputs = request.outputs;
		ASSERT_EQ(request.inputs.size(), 1u);
		EXPECT_EQ(request.inputs[0].name, "points");
		EXPECT_EQ(request.inputs[0].kind, render::NeuralBindingKind::Buffer);
		EXPECT_EQ(request.inputs[0].modelDType, "float32");
		EXPECT_EQ(request.inputs[0].tensor.dtype, bridge::DType::Float32);
		EXPECT_EQ(request.inputs[0].tensor.shape, (std::vector<int64_t>{2, 12}));
		EXPECT_EQ(request.inputs[0].view.kind, bridge::ExternalMemoryKind::OpaqueHandle);
		EXPECT_NE(request.inputs[0].view.nativeHandle, 0u);
		EXPECT_GT(request.inputs[0].view.allocationSize, 0u);
		ASSERT_EQ(request.outputs.size(), 1u);
		EXPECT_EQ(request.outputs[0].name, "outputImage");
		EXPECT_EQ(request.outputs[0].tensor.dtype, bridge::DType::Float16);
		EXPECT_EQ(request.outputs[0].tensor.shape, (std::vector<int64_t>{16, 16, 4}));
		EXPECT_EQ(request.outputs[0].view.kind, bridge::ExternalMemoryKind::OpaqueHandle);
		EXPECT_NE(request.outputs[0].view.nativeHandle, 0u);
		EXPECT_GT(request.outputs[0].view.allocationSize, 0u);
	};
	ASSERT_TRUE(cache.SupportsNeuralBackend(kCudaSelection));

	RenderGraph::NeuralExecution neuralExecution;
	neuralExecution.device = &*exportDevice.device;
	neuralExecution.queue = exportDevice.queue.get();
	neuralExecution.timeoutNs = 5'000'000'000;
	neuralExecution.executor = &executor;
	neuralExecution.preference = bridge::BackendPreference::CUDA;
	neuralExecution.selection = bridge::BackendSelection{bridge::Backend::CUDA, 0, {}};

	vk::CommandPoolCreateInfo poolInfo(
		vk::CommandPoolCreateFlagBits::eResetCommandBuffer, m_graphicsQueueFamily);
	vk::raii::CommandPool pool(*exportDevice.device, poolInfo);
	vk::CommandBufferAllocateInfo allocInfo(*pool, vk::CommandBufferLevel::ePrimary, 1);
	vk::raii::CommandBuffers commandBuffers(*exportDevice.device, allocInfo);
	vk::raii::CommandBuffer& cmd = commandBuffers[0];
	cmd.begin(vk::CommandBufferBeginInfo(vk::CommandBufferUsageFlagBits::eOneTimeSubmit));
	graph.Execute(*cmd, cache, ctx, profiler, profile, &neuralExecution);
	cmd.end();
	const vk::SubmitInfo submitInfo({}, {}, {}, 1, &(*cmd));
	exportDevice.queue->SubmitAndWait(submitInfo);
	exportDevice.device->waitIdle();

	ASSERT_EQ(executorCalls, 1);
	ASSERT_EQ(inputs.size(), 1u);
	EXPECT_EQ(inputs[0].name, "points");
	EXPECT_EQ(inputs[0].kind, render::NeuralBindingKind::Buffer);
	EXPECT_EQ(inputs[0].modelDType, "float32");
	EXPECT_EQ(inputs[0].tensor.dtype, bridge::DType::Float32);
	EXPECT_EQ(inputs[0].tensor.shape, (std::vector<int64_t>{2, 12}));
	EXPECT_EQ(inputs[0].view.kind, bridge::ExternalMemoryKind::OpaqueHandle);
	EXPECT_NE(inputs[0].view.nativeHandle, 0u);
	EXPECT_GT(inputs[0].view.allocationSize, 0u);
	ASSERT_EQ(outputs.size(), 1u);
	EXPECT_EQ(outputs[0].name, "outputImage");
	EXPECT_EQ(outputs[0].tensor.shape, (std::vector<int64_t>{16, 16, 4}));
	EXPECT_EQ(outputs[0].view.kind, bridge::ExternalMemoryKind::OpaqueHandle);
	EXPECT_NE(outputs[0].view.nativeHandle, 0u);
	EXPECT_GT(outputs[0].view.allocationSize, 0u);
	EXPECT_EQ(pointBuffer->State(), BufferState::TransferSrc);
	EXPECT_EQ(output.State(), ImageState::ColorShaderRead);

	const size_t neuralIndex = PlanIndex(graph.ExecutionPlan(), "neural");
	ASSERT_NE(neuralIndex, static_cast<size_t>(-1));
	const GraphBarrierPlan& plan = graph.LastBarrierPlan();
	ASSERT_EQ(plan.nodes.size(), 2u);
	const GraphNodeBarrierPlan& nodePlan = plan.nodes[neuralIndex];
	ASSERT_EQ(nodePlan.neuralReadBefore.buffers.size(), 1u);
	EXPECT_EQ(nodePlan.neuralReadBefore.buffers[0].buffer, pointBuffer);
	EXPECT_EQ(nodePlan.neuralReadBefore.buffers[0].before, BufferState::TransferDst);
	EXPECT_EQ(nodePlan.neuralReadBefore.buffers[0].after, BufferState::TransferSrc);
	EXPECT_TRUE(nodePlan.neuralReadAfter.buffers.empty());
	EXPECT_TRUE(nodePlan.neuralWriteBefore.buffers.empty());
	EXPECT_TRUE(nodePlan.neuralWriteAfter.buffers.empty());
	for (const GraphNodeBarrierPlan& planNode : plan.nodes)
	{
		EXPECT_TRUE(planNode.passBefore.buffers.empty());
		EXPECT_TRUE(planNode.passAfter.buffers.empty());
		EXPECT_TRUE(planNode.neuralReadAfter.buffers.empty());
		EXPECT_TRUE(planNode.neuralWriteBefore.buffers.empty());
		EXPECT_TRUE(planNode.neuralWriteAfter.buffers.empty());
	}
	ASSERT_EQ(plan.finalBufferStates.size(), 1u);
	EXPECT_EQ(plan.finalBufferStates.at(const_cast<Buffer*>(pointBuffer)),
	          BufferState::TransferSrc);
	EXPECT_EQ(plan.finalImageStates.at(&output), ImageState::ColorShaderRead);
}

TEST_F(NeuralPassAccessTest, BackendSwitchClearsPoolOnlyWhenSelectionChanges)
{
	if (!m_hasVulkan)
		GTEST_SKIP() << "No Vulkan-capable GPU found.";

	neurus::test::ExportableDevice exportDevice;
	if (!exportDevice.Create(PhysicalDevice(), m_graphicsQueueFamily, true))
		GTEST_SKIP() << "Vulkan transport-buffer export with timeline semaphores is unsupported.";

	auto renderer = std::make_unique<DeferredRenderer>(
		*exportDevice.device, PhysicalDevice(), *exportDevice.queue,
		m_graphicsQueueFamily, vk::Extent2D{16, 16});
	RenderCache& cache = renderer->GetRenderCache();
	ASSERT_TRUE(cache.SupportsNeuralBackend(kCpuSelection));
	ASSERT_TRUE(cache.SupportsNeuralBackend(kCudaSelection));

	std::vector<std::string> events;
	int resolveCalls = 0;
	int syncCalls = 0;
	int previousSyncCalls = 0;
	bool poolPresentDuringSync = false;
	std::shared_ptr<bridge::ExternalBuffer> poolProbe;
	render::NeuralPassExecutor executor;
	executor.resolveBackend = [&](const bridge::BackendPreference preference,
	                              const bridge::DeviceUUID& uuid)
	{
		events.emplace_back("resolve");
		++resolveCalls;
		if (preference == bridge::BackendPreference::CUDA)
			return bridge::BackendSelection{bridge::Backend::CUDA, 0, uuid};
		return bridge::BackendSelection{bridge::Backend::CPU, 0, uuid};
	};
	executor.isAvailable = [](const bridge::BackendPreference, const bridge::DeviceUUID&)
	{
		return true;
	};
	executor.run = [](const render::NeuralPassRequest&) {};
	executor.synchronize = [&]()
	{
		events.emplace_back("synchronize");
		++syncCalls;
	};
	executor.synchronizePrevious = [&]()
	{
		events.emplace_back("synchronizePrevious");
		++previousSyncCalls;
		if (poolProbe)
			poolPresentDuringSync =
				cache.AcquireNeuralBuffer("test/key", 64, kCpuSelection).get() == poolProbe.get();
	};
	renderer->SetNeuralExecutor(std::move(executor));

	// The initial Automatic resolution settles the CPU selection; accounting
	// starts once that baseline exists.
	events.clear();
	resolveCalls = 0;
	syncCalls = 0;
	previousSyncCalls = 0;
	poolPresentDuringSync = false;

	const auto initial = cache.AcquireNeuralBuffer("test/key", 64, kCpuSelection);
	ASSERT_NE(initial, nullptr);
	EXPECT_EQ(initial->View().kind, bridge::ExternalMemoryKind::HostPointer);
	const std::uint64_t initialGeneration = initial->Generation();
	poolProbe = initial;

	renderer->HandleNeuralBackend(NeuralBackend::CPU);
	EXPECT_EQ(resolveCalls, 1);
	EXPECT_EQ(events, (std::vector<std::string>{"resolve"}));
	EXPECT_EQ(syncCalls, 0);
	EXPECT_EQ(previousSyncCalls, 0);
	EXPECT_EQ(cache.AcquireNeuralBuffer("test/key", 64, kCpuSelection).get(), initial.get());
	EXPECT_EQ(cache.AcquireNeuralBuffer("test/key", 64, kCpuSelection)->Generation(),
	          initialGeneration);

	events.clear();
	renderer->HandleNeuralBackend(NeuralBackend::CUDA);
	EXPECT_EQ(resolveCalls, 2);
	EXPECT_EQ(events, (std::vector<std::string>{"resolve", "synchronizePrevious"}));
	EXPECT_EQ(syncCalls, 0);
	EXPECT_EQ(previousSyncCalls, 1);
	EXPECT_TRUE(poolPresentDuringSync);
	const auto afterCudaClear = cache.AcquireNeuralBuffer("test/key", 64, kCpuSelection);
	ASSERT_NE(afterCudaClear, nullptr);
	EXPECT_NE(afterCudaClear.get(), initial.get());
	EXPECT_NE(afterCudaClear->Generation(), initialGeneration);
	const auto cudaBuffer = cache.AcquireNeuralBuffer("cuda/key", 64, kCudaSelection);
	ASSERT_NE(cudaBuffer, nullptr);
	EXPECT_EQ(cudaBuffer->Selection().backend, bridge::Backend::CUDA);
	EXPECT_EQ(cudaBuffer->View().kind, bridge::ExternalMemoryKind::OpaqueHandle);
	EXPECT_NE(cudaBuffer->View().nativeHandle, 0u);
	EXPECT_GT(cudaBuffer->View().allocationSize, 0u);
	EXPECT_NE(cudaBuffer->Generation(), initialGeneration);
	poolProbe = afterCudaClear;
	poolPresentDuringSync = false;

	events.clear();
	renderer->HandleNeuralBackend(NeuralBackend::CPU);
	EXPECT_EQ(events, (std::vector<std::string>{"resolve", "synchronizePrevious"}));
	EXPECT_EQ(previousSyncCalls, 2);
	EXPECT_TRUE(poolPresentDuringSync);
	const auto afterCpuReturn = cache.AcquireNeuralBuffer("test/key", 64, kCpuSelection);
	ASSERT_NE(afterCpuReturn, nullptr);
	EXPECT_NE(afterCpuReturn.get(), afterCudaClear.get());
	EXPECT_NE(afterCpuReturn->Generation(), afterCudaClear->Generation());
	EXPECT_EQ(afterCpuReturn->View().kind, bridge::ExternalMemoryKind::HostPointer);

	events.clear();
	const int previousSyncBeforeRepeat = previousSyncCalls;
	const int totalSyncBeforeRepeat = syncCalls + previousSyncCalls;
	renderer->HandleNeuralBackend(NeuralBackend::CPU);
	EXPECT_EQ(events, (std::vector<std::string>{"resolve"}));
	EXPECT_EQ(previousSyncCalls, previousSyncBeforeRepeat);
	EXPECT_EQ(syncCalls + previousSyncCalls, totalSyncBeforeRepeat);
	EXPECT_EQ(cache.AcquireNeuralBuffer("test/key", 64, kCpuSelection).get(),
	          afterCpuReturn.get());
	EXPECT_EQ(cache.AcquireNeuralBuffer("test/key", 64, kCpuSelection)->Generation(),
	          afterCpuReturn->Generation());
}

TEST_F(NeuralPassAccessTest, BackendSwitchSynchronizeFailureRetainsSelectionAndPool)
{
	if (!m_hasVulkan)
		GTEST_SKIP() << "No Vulkan-capable GPU found.";

	neurus::test::ExportableDevice exportDevice;
	if (!exportDevice.Create(PhysicalDevice(), m_graphicsQueueFamily, true))
		GTEST_SKIP() << "Vulkan transport-buffer export with timeline semaphores is unsupported.";

	auto renderer = std::make_unique<DeferredRenderer>(
		*exportDevice.device, PhysicalDevice(), *exportDevice.queue,
		m_graphicsQueueFamily, vk::Extent2D{16, 16});
	RenderCache& cache = renderer->GetRenderCache();
	ASSERT_TRUE(cache.SupportsNeuralBackend(kCudaSelection));

	std::vector<std::string> events;
	int previousSyncCalls = 0;
	int syncCalls = 0;
	bool failSynchronize = false;
	bool failResizeSynchronize = false;
	render::NeuralPassExecutor executor;
	executor.resolveBackend = [&](const bridge::BackendPreference preference,
	                              const bridge::DeviceUUID& uuid)
	{
		events.emplace_back("resolve");
		if (preference == bridge::BackendPreference::CUDA)
			return bridge::BackendSelection{bridge::Backend::CUDA, 0, uuid};
		return bridge::BackendSelection{bridge::Backend::CPU, 0, uuid};
	};
	executor.isAvailable = [](const bridge::BackendPreference, const bridge::DeviceUUID&)
	{
		return true;
	};
	executor.run = [](const render::NeuralPassRequest&) {};
	executor.synchronize = [&]()
	{
		events.emplace_back("synchronize");
		++syncCalls;
		if (failResizeSynchronize)
			throw std::runtime_error("synthetic resize synchronization failure");
	};
	executor.synchronizePrevious = [&]()
	{
		events.emplace_back("synchronizePrevious");
		++previousSyncCalls;
		if (failSynchronize)
			throw std::runtime_error("synthetic synchronization failure");
	};
	renderer->SetNeuralExecutor(std::move(executor));
	events.clear();
	previousSyncCalls = 0;
	syncCalls = 0;

	const auto initial = cache.AcquireNeuralBuffer("test/key", 64, kCpuSelection);
	ASSERT_NE(initial, nullptr);
	const std::uint64_t initialGeneration = initial->Generation();

	failSynchronize = true;
	events.clear();
	renderer->HandleNeuralBackend(NeuralBackend::CUDA);
	EXPECT_EQ(events, (std::vector<std::string>{"resolve", "synchronizePrevious"}));
	EXPECT_EQ(previousSyncCalls, 1);
	EXPECT_EQ(cache.AcquireNeuralBuffer("test/key", 64, kCpuSelection).get(), initial.get());
	EXPECT_EQ(cache.AcquireNeuralBuffer("test/key", 64, kCpuSelection)->Generation(),
	          initialGeneration);

	// The retained selection is still CPU, so resolving CPU again is a no-op.
	events.clear();
	renderer->HandleNeuralBackend(NeuralBackend::CPU);
	EXPECT_EQ(events, (std::vector<std::string>{"resolve"}));
	EXPECT_EQ(previousSyncCalls, 1);
	EXPECT_EQ(cache.AcquireNeuralBuffer("test/key", 64, kCpuSelection).get(), initial.get());
	EXPECT_EQ(cache.AcquireNeuralBuffer("test/key", 64, kCpuSelection)->Generation(),
	          initialGeneration);

	// A later extent resize synchronizes the active CPU selection through the
	// synchronize hook rather than the failed switch's previous-selection hook.
	cache.GetAttachment(AttachmentName::HDRColor, {16, 16});
	ASSERT_TRUE(cache.HasAttachment(AttachmentName::HDRColor));
	failResizeSynchronize = true;
	events.clear();
	renderer->HandleResize(32, 32, ResizePhase::Settled);
	EXPECT_EQ(events, (std::vector<std::string>{"synchronize"}));
	EXPECT_EQ(syncCalls, 1);
	EXPECT_EQ(previousSyncCalls, 1);
	EXPECT_EQ(renderer->GetExtent(), (vk::Extent2D{32, 32}));
	EXPECT_FALSE(cache.HasAttachment(AttachmentName::HDRColor));
	EXPECT_EQ(cache.AcquireNeuralBuffer("test/key", 64, kCpuSelection).get(), initial.get());
	EXPECT_EQ(cache.AcquireNeuralBuffer("test/key", 64, kCpuSelection)->Generation(),
	          initialGeneration);

	failResizeSynchronize = false;
	events.clear();
	renderer->HandleResize(48, 48, ResizePhase::Settled);
	EXPECT_EQ(events, (std::vector<std::string>{"synchronize"}));
	EXPECT_EQ(syncCalls, 2);
	EXPECT_EQ(previousSyncCalls, 1);
	const auto afterResizeClear = cache.AcquireNeuralBuffer("test/key", 64, kCpuSelection);
	ASSERT_NE(afterResizeClear, nullptr);
	EXPECT_NE(afterResizeClear.get(), initial.get());
	EXPECT_NE(afterResizeClear->Generation(), initialGeneration);

	failSynchronize = false;
	events.clear();
	renderer->HandleNeuralBackend(NeuralBackend::CUDA);
	EXPECT_EQ(events, (std::vector<std::string>{"resolve", "synchronizePrevious"}));
	EXPECT_EQ(previousSyncCalls, 2);
	const auto afterRetry = cache.AcquireNeuralBuffer("test/key", 64, kCpuSelection);
	ASSERT_NE(afterRetry, nullptr);
	EXPECT_NE(afterRetry.get(), afterResizeClear.get());
	EXPECT_NE(afterRetry->Generation(), afterResizeClear->Generation());
}

TEST_F(NeuralPassAccessTest, SetNeuralExecutorFailureRestoresPreviousHooks)
{
	if (!m_hasVulkan)
		GTEST_SKIP() << "No Vulkan-capable GPU found.";

	neurus::test::ExportableDevice exportDevice;
	if (!exportDevice.Create(PhysicalDevice(), m_graphicsQueueFamily, true))
		GTEST_SKIP() << "Vulkan transport-buffer export with timeline semaphores is unsupported.";

	auto renderer = std::make_unique<DeferredRenderer>(
		*exportDevice.device, PhysicalDevice(), *exportDevice.queue,
		m_graphicsQueueFamily, vk::Extent2D{16, 16});
	RenderCache& cache = renderer->GetRenderCache();
	ASSERT_TRUE(cache.SupportsNeuralBackend(kCudaSelection));

	std::vector<std::string> events;
	int oldResolveCalls = 0;
	int oldSyncCalls = 0;
	int oldPreviousSyncCalls = 0;
	bool failOldSynchronize = false;
	render::NeuralPassExecutor oldExecutor;
	oldExecutor.resolveBackend = [&](const bridge::BackendPreference preference,
	                                 const bridge::DeviceUUID& uuid)
	{
		events.emplace_back("oldResolve");
		++oldResolveCalls;
		if (preference == bridge::BackendPreference::CUDA)
			return bridge::BackendSelection{bridge::Backend::CUDA, 0, uuid};
		return bridge::BackendSelection{bridge::Backend::CPU, 0, uuid};
	};
	oldExecutor.isAvailable = [](const bridge::BackendPreference, const bridge::DeviceUUID&)
	{
		return true;
	};
	oldExecutor.run = [](const render::NeuralPassRequest&) {};
	oldExecutor.synchronize = [&]()
	{
		events.emplace_back("oldSynchronize");
		++oldSyncCalls;
		if (failOldSynchronize)
			throw std::runtime_error("synthetic old executor synchronization failure");
	};
	oldExecutor.synchronizePrevious = [&]()
	{
		events.emplace_back("oldSynchronizePrevious");
		++oldPreviousSyncCalls;
	};

	int newResolveCalls = 0;
	int newSyncCalls = 0;
	int newPreviousSyncCalls = 0;
	render::NeuralPassExecutor newExecutor;
	newExecutor.resolveBackend = [&](const bridge::BackendPreference,
	                                 const bridge::DeviceUUID& uuid)
	{
		events.emplace_back("newResolve");
		++newResolveCalls;
		return bridge::BackendSelection{bridge::Backend::CPU, 0, uuid};
	};
	newExecutor.isAvailable = [](const bridge::BackendPreference, const bridge::DeviceUUID&)
	{
		return true;
	};
	newExecutor.run = [](const render::NeuralPassRequest&) {};
	newExecutor.synchronize = [&]()
	{
		events.emplace_back("newSynchronize");
		++newSyncCalls;
	};
	newExecutor.synchronizePrevious = [&]()
	{
		events.emplace_back("newSynchronizePrevious");
		++newPreviousSyncCalls;
	};

	renderer->SetNeuralExecutor(std::move(oldExecutor));
	// The seeded CPU selection makes the initial resolution a no-op.
	EXPECT_EQ(events, (std::vector<std::string>{"oldResolve"}));
	EXPECT_EQ(oldSyncCalls, 0);
	EXPECT_EQ(oldPreviousSyncCalls, 0);
	events.clear();
	oldResolveCalls = 0;

	// Switch the old executor to CUDA and create a CUDA transport pool entry.
	renderer->HandleNeuralBackend(NeuralBackend::CUDA);
	EXPECT_EQ(events, (std::vector<std::string>{"oldResolve", "oldSynchronizePrevious"}));
	EXPECT_EQ(oldPreviousSyncCalls, 1);
	auto cudaBuffer = cache.AcquireNeuralBuffer("test/key", 64, kCudaSelection);
	ASSERT_NE(cudaBuffer, nullptr);
	EXPECT_EQ(cudaBuffer->Selection().backend, bridge::Backend::CUDA);
	EXPECT_EQ(cudaBuffer->View().kind, bridge::ExternalMemoryKind::OpaqueHandle);
	const std::uint64_t cudaGeneration = cudaBuffer->Generation();
	const std::weak_ptr<bridge::ExternalBuffer> cudaWeak = cudaBuffer;
	cudaBuffer.reset();

	// Replacing the executor resolves CPU and synchronizes the evicted CUDA
	// selection through the old hooks. That sync fails, so the old hooks, CUDA
	// selection and pool must be restored/retained rather than left replaced.
	failOldSynchronize = true;
	events.clear();
	renderer->SetNeuralExecutor(std::move(newExecutor));
	EXPECT_EQ(events, (std::vector<std::string>{"newResolve", "oldSynchronize"}));
	EXPECT_EQ(oldResolveCalls, 1);
	EXPECT_EQ(newResolveCalls, 1);
	EXPECT_EQ(newSyncCalls, 0);
	EXPECT_EQ(newPreviousSyncCalls, 0);
	EXPECT_EQ(oldSyncCalls, 1);
	EXPECT_EQ(oldPreviousSyncCalls, 1);
	EXPECT_FALSE(cudaWeak.expired());
	{
		const auto retained = cache.AcquireNeuralBuffer("test/key", 64, kCudaSelection);
		ASSERT_NE(retained, nullptr);
		EXPECT_EQ(retained.get(), cudaWeak.lock().get());
		EXPECT_EQ(retained->Generation(), cudaGeneration);
	}

	// A subsequent resize must use the restored old executor's synchronize hook,
	// not the rejected executor left active.
	failOldSynchronize = false;
	events.clear();
	renderer->HandleResize(32, 32, ResizePhase::Settled);
	EXPECT_EQ(events, (std::vector<std::string>{"oldSynchronize"}));
	EXPECT_EQ(oldResolveCalls, 1);
	EXPECT_EQ(oldSyncCalls, 2);
	EXPECT_EQ(newSyncCalls, 0);
	EXPECT_EQ(newPreviousSyncCalls, 0);
	EXPECT_TRUE(cudaWeak.expired());
	const auto afterClear = cache.AcquireNeuralBuffer("test/key", 64, kCudaSelection);
	ASSERT_NE(afterClear, nullptr);
	EXPECT_GT(afterClear->Generation(), cudaGeneration);

	// The restored old resolve/previous hooks also handle a later selection switch.
	events.clear();
	renderer->HandleNeuralBackend(NeuralBackend::CPU);
	EXPECT_EQ(events, (std::vector<std::string>{"oldResolve", "oldSynchronizePrevious"}));
	EXPECT_EQ(oldResolveCalls, 2);
	EXPECT_EQ(oldPreviousSyncCalls, 2);
	EXPECT_EQ(newResolveCalls, 1);
	EXPECT_EQ(newSyncCalls, 0);
	EXPECT_EQ(newPreviousSyncCalls, 0);
}

TEST_F(NeuralPassAccessTest, CudaSelectionFallsBackThroughTransportSupport)
{
	if (!m_hasVulkan)
		GTEST_SKIP() << "No Vulkan-capable GPU found.";

	auto renderer = std::make_unique<DeferredRenderer>(
		*m_device, PhysicalDevice(), *m_queue, m_graphicsQueueFamily, vk::Extent2D{16, 16});
	RenderCache& cache = renderer->GetRenderCache();
	const bool supportsCuda = cache.SupportsNeuralBackend(kCudaSelection);
	const bridge::VulkanInteropPlan plan = bridge::QueryVulkanInterop(
		static_cast<VkPhysicalDevice>(*PhysicalDevice()));
	EXPECT_EQ(supportsCuda, plan.externalMemory && plan.externalHandleType != 0);

	std::vector<std::string> events;
	int resolveCalls = 0;
	int syncCalls = 0;
	int previousSyncCalls = 0;
	render::NeuralPassExecutor executor;
	executor.resolveBackend = [&](const bridge::BackendPreference preference,
	                              const bridge::DeviceUUID& uuid)
	{
		events.emplace_back("resolve");
		++resolveCalls;
		if (preference == bridge::BackendPreference::CUDA)
			return bridge::BackendSelection{bridge::Backend::CUDA, 0, uuid};
		return bridge::BackendSelection{bridge::Backend::CPU, 0, uuid};
	};
	executor.isAvailable = [](const bridge::BackendPreference, const bridge::DeviceUUID&)
	{
		return true;
	};
	executor.run = [](const render::NeuralPassRequest&) {};
	executor.synchronize = [&]()
	{
		events.emplace_back("synchronize");
		++syncCalls;
	};
	executor.synchronizePrevious = [&]()
	{
		events.emplace_back("synchronizePrevious");
		++previousSyncCalls;
	};
	renderer->SetNeuralExecutor(std::move(executor));
	events.clear();
	resolveCalls = 0;
	syncCalls = 0;
	previousSyncCalls = 0;

	const auto baseline = cache.AcquireNeuralBuffer("test/key", 64, kCpuSelection);
	ASSERT_NE(baseline, nullptr);
	const std::uint64_t baselineGeneration = baseline->Generation();

	renderer->HandleNeuralBackend(NeuralBackend::CUDA);
	EXPECT_EQ(resolveCalls, 1);
	ASSERT_FALSE(events.empty());
	EXPECT_EQ(events.front(), "resolve");
	if (supportsCuda)
	{
		EXPECT_EQ(events, (std::vector<std::string>{"resolve", "synchronizePrevious"}));
		EXPECT_EQ(previousSyncCalls, 1);
		const auto refreshed = cache.AcquireNeuralBuffer("test/key", 64, kCpuSelection);
		ASSERT_NE(refreshed, nullptr);
		EXPECT_NE(refreshed.get(), baseline.get());
		EXPECT_NE(refreshed->Generation(), baselineGeneration);
		EXPECT_EQ(refreshed->View().kind, bridge::ExternalMemoryKind::HostPointer);
	}
	else
	{
		EXPECT_EQ(events, (std::vector<std::string>{"resolve"}));
		EXPECT_EQ(syncCalls, 0);
		EXPECT_EQ(previousSyncCalls, 0);
		const auto retained = cache.AcquireNeuralBuffer("test/key", 64, kCpuSelection);
		ASSERT_NE(retained, nullptr);
		EXPECT_EQ(retained.get(), baseline.get());
		EXPECT_EQ(retained->Generation(), baselineGeneration);
		EXPECT_THROW(cache.AcquireNeuralBuffer("probe/cuda", 64, kCudaSelection),
		             std::runtime_error);
	}
}

TEST_F(NeuralPassAccessTest, ResizeClearsNeuralPoolAfterSynchronize)
{
	if (!m_hasVulkan)
		GTEST_SKIP() << "No Vulkan-capable GPU found.";

	auto renderer = std::make_unique<DeferredRenderer>(
		*m_device, PhysicalDevice(), *m_queue, m_graphicsQueueFamily, vk::Extent2D{16, 16});
	RenderCache& cache = renderer->GetRenderCache();

	std::vector<std::string> events;
	int syncCalls = 0;
	bool failSynchronize = false;
	bool poolPresentDuringSync = false;
	std::weak_ptr<bridge::ExternalBuffer> expectedPoolEntry;
	vk::DeviceSize expectedPoolSize = 64;
	render::NeuralPassExecutor executor;
	executor.resolveBackend = [](const bridge::BackendPreference, const bridge::DeviceUUID& uuid)
	{
		return bridge::BackendSelection{bridge::Backend::CPU, 0, uuid};
	};
	executor.isAvailable = [](const bridge::BackendPreference, const bridge::DeviceUUID&)
	{
		return true;
	};
	executor.run = [](const render::NeuralPassRequest&) {};
	executor.synchronize = [&]()
	{
		events.emplace_back("synchronize");
		++syncCalls;
		if (const auto expected = expectedPoolEntry.lock())
		{
			const auto probe =
				cache.AcquireNeuralBuffer("resize/key", expectedPoolSize, kCpuSelection);
			poolPresentDuringSync = probe.get() == expected.get();
		}
		if (failSynchronize)
			throw std::runtime_error("synthetic resize synchronization failure");
	};
	executor.synchronizePrevious = [&]() { events.emplace_back("synchronizePrevious"); };
	renderer->SetNeuralExecutor(std::move(executor));
	events.clear();
	syncCalls = 0;

	cache.GetAttachment(AttachmentName::HDRColor, {16, 16});
	ASSERT_TRUE(cache.HasAttachment(AttachmentName::HDRColor));
	std::weak_ptr<bridge::ExternalBuffer> initialWeak;
	std::uint64_t initialGeneration = 0;
	{
		const auto initial = cache.AcquireNeuralBuffer("resize/key", 64, kCpuSelection);
		ASSERT_NE(initial, nullptr);
		initialGeneration = initial->Generation();
		initialWeak = initial;
	}
	expectedPoolEntry = initialWeak;
	expectedPoolSize = 64;
	poolPresentDuringSync = false;

	renderer->HandleResize(32, 32, ResizePhase::Settled);
	EXPECT_EQ(events, (std::vector<std::string>{"synchronize"}));
	EXPECT_EQ(syncCalls, 1);
	EXPECT_TRUE(poolPresentDuringSync);
	EXPECT_EQ(renderer->GetExtent(), (vk::Extent2D{32, 32}));
	EXPECT_FALSE(cache.HasAttachment(AttachmentName::HDRColor));
	EXPECT_TRUE(initialWeak.expired());
	std::weak_ptr<bridge::ExternalBuffer> resizedWeak;
	std::uint64_t resizedGeneration = 0;
	{
		const auto afterResize = cache.AcquireNeuralBuffer("resize/key", 64, kCpuSelection);
		ASSERT_NE(afterResize, nullptr);
		resizedGeneration = afterResize->Generation();
		EXPECT_NE(resizedGeneration, initialGeneration);
		resizedWeak = afterResize;
	}

	// Ensure a screen-space attachment exists before the failing resize: the
	// failed synchronization must retain the neural pool but still clean it up.
	cache.GetAttachment(AttachmentName::HDRColor, {32, 32});
	ASSERT_TRUE(cache.HasAttachment(AttachmentName::HDRColor));
	expectedPoolEntry = resizedWeak;
	expectedPoolSize = 64;
	poolPresentDuringSync = false;
	failSynchronize = true;
	events.clear();

	renderer->HandleResize(48, 48, ResizePhase::Settled);
	EXPECT_EQ(events, (std::vector<std::string>{"synchronize"}));
	EXPECT_EQ(syncCalls, 2);
	EXPECT_TRUE(poolPresentDuringSync);
	EXPECT_EQ(renderer->GetExtent(), (vk::Extent2D{48, 48}));
	EXPECT_FALSE(cache.HasAttachment(AttachmentName::HDRColor));
	EXPECT_FALSE(resizedWeak.expired());

	// The next frame needs a buffer at the new extent. Replacing the keyed
	// entry at a different size must keep the unsynchronized old allocation
	// alive in retired storage rather than freeing it.
	std::weak_ptr<bridge::ExternalBuffer> nextSizeWeak;
	std::uint64_t nextSizeGeneration = 0;
	{
		const auto nextSize = cache.AcquireNeuralBuffer("resize/key", 128, kCpuSelection);
		ASSERT_NE(nextSize, nullptr);
		const auto oldEntry = resizedWeak.lock();
		ASSERT_NE(oldEntry, nullptr);
		EXPECT_NE(nextSize.get(), oldEntry.get());
		nextSizeGeneration = nextSize->Generation();
		EXPECT_GT(nextSizeGeneration, resizedGeneration);
		nextSizeWeak = nextSize;
	}
	EXPECT_FALSE(resizedWeak.expired());

	expectedPoolEntry = nextSizeWeak;
	expectedPoolSize = 128;
	poolPresentDuringSync = false;
	failSynchronize = false;
	events.clear();

	renderer->HandleResize(64, 64, ResizePhase::Settled);
	EXPECT_EQ(events, (std::vector<std::string>{"synchronize"}));
	EXPECT_EQ(syncCalls, 3);
	EXPECT_TRUE(poolPresentDuringSync);
	EXPECT_EQ(renderer->GetExtent(), (vk::Extent2D{64, 64}));
	EXPECT_TRUE(resizedWeak.expired());
	EXPECT_TRUE(nextSizeWeak.expired());
	const auto afterClear = cache.AcquireNeuralBuffer("resize/key", 128, kCpuSelection);
	ASSERT_NE(afterClear, nullptr);
	EXPECT_GT(afterClear->Generation(), nextSizeGeneration);
}
