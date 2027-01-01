/** @file test_shader_controller.cpp
 * Tests pooled shader edits, undo replay, and synchronous pooled edits.
 */

#include <gtest/gtest.h>

#include <memory>
#include <sstream>
#include <algorithm>
#include <stdexcept>

#include <cereal/archives/json.hpp>
#include <cereal/types/memory.hpp>
#include <cereal/types/polymorphic.hpp>

#include "editor/controllers/ShaderController.hpp"
#include "editor/controllers/GraphEditController.hpp"
#include "editor/operations/ShaderEditOperations.hpp"
#include "editor/events/EventBus.hpp"
#include "editor/events/ShaderEvents.hpp"
#include "shared/OperationTestAccess.hpp"
#include "editor/operations/OperationManager.hpp"
#include "editor/operations/registrations/OperationRegistration.hpp"
#include "editor/operations/ShaderOperations.hpp"
#include "asset/ResourceManager.hpp"
#include "asset/components/GraphComponent.hpp"
#include "asset/components/ResourceComponent.hpp"
#include "asset/data/RenderGraphNodeData.hpp"
#include "asset/data/NeuralManifest.hpp"
#include "asset/data/render_graph/RenderGraphRecord.hpp"
#include "editor/Editor.hpp"
#include "editor/RenderManager.hpp"
#include "editor/events/GraphEvents.hpp"
#include "core/RenderConfig.hpp"
#include "core/Log.hpp"
#include "render_api/RenderRequestSink.hpp"
#include "render_api/RenderRequests.hpp"
#include "shader/NeuralShader.hpp"
#include "shader/RenderShader.hpp"
#include "shader/ComputeShader.hpp"
#include "asset/data/ShaderData.hpp"
#include "shader/ShaderLibrary.hpp"
#include "shader/ShaderParser.hpp"
#include "shader/ShaderGraphTranslator.hpp"
#include "asset/data/render_graph/CPUGraphValidation.hpp"
#include "shader/BuiltInRenderData.hpp"
#include "asset/data/render_graph/PassKinds.hpp"
#include "asset/data/shader/ShaderUnit.hpp"
#include "scene/Mesh.hpp"
#include "scene/Scene.hpp"
#include "asset/ResourceManager.hpp"

#include <fstream>
#include <sstream>

using namespace neurus;

namespace {

/** @brief Serializes an op through a base pointer and reconstructs it via cereal. */
std::unique_ptr<Operation> RoundTrip(const std::unique_ptr<Operation>& op)
{
	std::stringstream ss;
	{
		cereal::JSONOutputArchive out(ss);
		out(cereal::make_nvp("op", op));
	}
	std::unique_ptr<Operation> restored;
	cereal::JSONInputArchive in(ss);
	in(cereal::make_nvp("op", restored));
	return restored;
}

struct RecordingSink final : render::RenderRequestSink
{
	void Post(render::RenderRequest&& request) override { posted.push_back(std::move(request)); }

	template<class T>
	int Count() const
	{
		int count = 0;
		for (const auto& request : posted)
			if (std::holds_alternative<T>(request)) ++count;
		return count;
	}

	const render::CompileRenderGraphRequest* LastGraphRequest() const
	{
		for (auto it = posted.rbegin(); it != posted.rend(); ++it)
			if (const auto* graph = std::get_if<render::CompileRenderGraphRequest>(&*it))
				return graph;
		return nullptr;
	}

	std::vector<render::RenderRequest> posted;
};

constexpr const char* kExpandedNeuralManifest = R"({
	"inputs": [
		{"kind": "image", "name": "image", "type": "sampler2D", "model_dtype": "float16",
		 "storage_dtype": "float16", "shape": ["H", "W", 4], "format": "rgba16f",
		 "usage": "storage_sampled"},
		{"kind": "image", "name": "mask", "type": "sampler2D", "model_dtype": "float16",
		 "storage_dtype": "float16", "shape": ["H", "W", 4], "format": "rgba16f",
		 "usage": "storage_sampled"}
	],
	"outputs": [
		{"kind": "image", "name": "outputImage", "type": "image2D", "model_dtype": "float16",
		 "storage_dtype": "float16", "shape": ["H", "W", 4], "format": "rgba16f",
		 "usage": "storage_sampled"},
		{"kind": "image", "name": "extraOut", "type": "image2D", "model_dtype": "float16",
		 "storage_dtype": "float16", "shape": ["H", "W", 4], "format": "rgba16f",
		 "usage": "storage_sampled"}
	]
})";

constexpr const char* kMaskedInputManifest = R"({
	"inputs": [
		{"kind": "image", "name": "image", "type": "sampler2D", "model_dtype": "float16",
		 "storage_dtype": "float16", "shape": ["H", "W", 4], "format": "rgba16f",
		 "usage": "storage_sampled"},
		{"kind": "image", "name": "mask", "type": "sampler2D", "model_dtype": "float16",
		 "storage_dtype": "float16", "shape": ["H", "W", 4], "format": "rgba16f",
		 "usage": "storage_sampled"}
	],
	"outputs": [
		{"kind": "image", "name": "outputImage", "type": "image2D", "model_dtype": "float16",
		 "storage_dtype": "float16", "shape": ["H", "W", 4], "format": "rgba16f",
		 "usage": "storage_sampled"}
	]
})";

constexpr const char* kRenamedOutputManifest = R"({
	"inputs": [
		{"kind": "image", "name": "image", "type": "sampler2D", "model_dtype": "float16",
		 "storage_dtype": "float16", "shape": ["H", "W", 4], "format": "rgba16f",
		 "usage": "storage_sampled"}
	],
	"outputs": [
		{"kind": "image", "name": "outputImage", "type": "image2D", "model_dtype": "float16",
		 "storage_dtype": "float16", "shape": ["H", "W", 4], "format": "rgba16f",
		 "usage": "storage_sampled"},
		{"kind": "image", "name": "nextOut", "type": "image2D", "model_dtype": "float16",
		 "storage_dtype": "float16", "shape": ["H", "W", 4], "format": "rgba16f",
		 "usage": "storage_sampled"}
	]
})";

constexpr const char* kReplacedOutputManifest = R"({
	"inputs": [
		{"kind": "image", "name": "image", "type": "sampler2D", "model_dtype": "float16",
		 "storage_dtype": "float16", "shape": ["H", "W", 4], "format": "rgba16f",
		 "usage": "storage_sampled"}
	],
	"outputs": [
		{"kind": "image", "name": "nextOut", "type": "image2D", "model_dtype": "float16",
		 "storage_dtype": "float16", "shape": ["H", "W", 4], "format": "rgba16f",
		 "usage": "storage_sampled"}
	]
})";

constexpr const char* kSingleInputManifest = R"({
	"inputs": [
		{"kind": "image", "name": "image", "type": "sampler2D", "model_dtype": "float16",
		 "storage_dtype": "float16", "shape": ["H", "W", 4], "format": "rgba16f",
		 "usage": "storage_sampled"}
	],
	"outputs": [
		{"kind": "image", "name": "outputImage", "type": "image2D", "model_dtype": "float16",
		 "storage_dtype": "float16", "shape": ["H", "W", 4], "format": "rgba16f",
		 "usage": "storage_sampled"}
	]
})";

struct NeuralNode
{
	std::string name;
	int shaderUid = 0;
	std::shared_ptr<NeuralShader> shader;
};

NeuralNode AddNeuralNode(Editor& editor, const std::string& id)
{
	auto& events = editor.GetEventQueue();
	std::string created, error;
	events.Emit(editor::intent::AddRenderGraphNode{"NeuralPass", id, &created, &error});
	EXPECT_TRUE(error.empty()) << error;
	const auto& graph = editor.GetRenderGraph();
	const auto* node = graph.FindNode(created);
	EXPECT_NE(node, nullptr);
	if (!node || !node->data.Pass() || !node->data.Pass()->shader)
		return {created, 0, {}};
	const int shaderUid = node->data.Pass()->shader->GetObjectID();
	return {created, shaderUid, editor.GetResourceManager().Get<NeuralShader>(shaderUid)};
}

void ConnectGraph(Editor& editor, const std::string& fromNode, const std::string& fromPort,
                  const std::string& toNode, const std::string& toPort)
{
	std::string error;
	editor.GetEventQueue().Emit(editor::intent::ConnectRenderGraph{
		{fromNode, fromPort}, {toNode, toPort}, &error});
	EXPECT_TRUE(error.empty()) << error;
}

void DisconnectGraph(Editor& editor, const std::string& toNode, const std::string& toPort)
{
	std::string error;
	editor.GetEventQueue().Emit(editor::intent::DisconnectRenderGraph{
		{toNode, toPort}, &error});
	EXPECT_TRUE(error.empty()) << error;
}

bool HasGraphDiagnostic(const std::vector<CPUGraphDiagnostic>& diagnostics,
                        const std::string& node, const std::string& port,
                        const std::string& text)
{
	return std::ranges::any_of(diagnostics, [&](const auto& diagnostic) {
		return diagnostic.node == node && diagnostic.port == port
		    && diagnostic.message.find(text) != std::string::npos;
	});
}

} // anonymous namespace

// ---------------------------------------------------------------------------
// Test Fixture
// ---------------------------------------------------------------------------

class ShaderControllerTest : public ::testing::Test
{
protected:
	static constexpr int kVertex = static_cast<int>(ShaderType::VERTEX);
	static constexpr ShaderType kStage = ShaderType::VERTEX;

	void SetUp() override
	{
		m_controller.Init(m_ctx);

		// Build a mesh with a CPU-only shader carrying seeded vertex+fragment
		// stages. GetStage() default-inserts the stage, so HasStage() is true.
		m_mesh = m_resources.Load<Mesh>();
		auto shader = m_resources.Load<RenderShader>("TestShader", "v.vert.glsl", "f.frag.glsl");
		shader->GetStage(ShaderType::VERTEX).code = "VERT_V0";
		shader->GetStage(ShaderType::FRAGMENT).code = "FRAG_V0";

		m_mesh->o_shader = shader;
		m_scene.UseMesh(m_mesh);
	}

	void Process() { m_eventBus.Process(); }

	void CreateVertexGraph()
	{
		m_eventBus.Emit(editor::event::ShaderGraphPresenceSetRequested{ShaderUid(), {kStage}, true});
	}

	/** @brief The editable pooled vertex stage for assertions. */
	ShaderUnit& VertexUnit() { return m_mesh->o_shader->GetStage(kStage); }
	ShaderUnit& LiveVertexUnit() { return m_mesh->o_shader->GetStage(kStage); }

	/** @brief The mesh's UID, used as the event payload. */
	int MeshObj() const { return m_mesh->GetObjectID(); }

	/** @brief The mesh shader's pooled UID, used by the shader-keyed events. */
	int ShaderUid() const { return m_mesh->o_shader->GetObjectID(); }

	EventQueue m_eventBus;
	Scene m_scene; // real scene so event UIDs resolve at dispatch/replay
	OperationManager m_operations{ m_eventBus };
	ResourceManager m_resources;
	RenderConfig m_config;
	ControllerContext m_ctx{ m_eventBus, m_resources, m_operations,
	                         [this]() { return &m_scene; },
	                         [this]() { return &m_config; } };
	GraphEditController m_graphEdits{m_ctx};
	ShaderController m_controller;
	std::shared_ptr<Mesh> m_mesh;
};

TEST(ShaderControllerGraphPorts, UnaliasedCustomInputSurvivesImmediateSaveAndReplay)
{
	Editor editor(nullptr);
	editor.Initialize();
	editor.NewScene();
	auto& events = editor.GetEventQueue();
	events.Emit(editor::intent::CreateRenderGraph{});
	events.Emit(editor::intent::AddRenderGraphNode{"CustomComputePass", "probe", nullptr});
	int shaderUid = -1;
	events.Emit(editor::intent::CreateRenderGraphShader{"probe", &shaderUid});
	const auto shader = editor.GetResourceManager().Get<ShaderData>(shaderUid);
	ASSERT_TRUE(shader);
	auto graph = editor.GetRenderManager().GraphData();
	ASSERT_TRUE(graph);
	const auto* node = graph->FindNode("probe");
	ASSERT_NE(node, nullptr);
	const int nodeUid = graph->NodeUid(*node);
	ASSERT_GT(nodeUid, 0);
	const auto definition = editor.GetResourceManager().Get<RenderGraphNodeData>(nodeUid);
	ASSERT_TRUE(definition);
	const auto original = shader->GetStage(ShaderType::COMPUTE).code;
	const auto marker = original.find("void main");
	ASSERT_NE(marker, std::string::npos);
	auto edited = original;
	edited.insert(marker, "layout(binding = 2) uniform sampler2D extraInput;\n");
	const auto history = editor.GetHistory().undo.size();
	std::string error;
	events.Emit(editor::intent::SetShaderUnitCode{
		shaderUid, static_cast<int>(ShaderType::COMPUTE), edited, &error});
	ASSERT_TRUE(error.empty()) << error;
	ASSERT_NE(graph->FindNode("probe")->FindInput("extraInput"), nullptr);
	const auto hasDefinitionInput = [&] {
		return std::ranges::any_of(definition->inputs, [](const CPUPort& port) {
			return port.name == "extraInput";
		});
	};
	EXPECT_TRUE(hasDefinitionInput()) << "Live custom socket was not synchronized to its pooled node definition";

	// Persist immediately: no unrelated graph operation may repair the definition.
	std::ostringstream saved;
	{
		cereal::JSONOutputArchive archive(saved);
		project::ResourceComponent(editor.GetResourceManager()).Save(archive);
		project::GraphComponent(graph, editor.GetResourceManager(), editor.GetRenderManager().Problems()).Save(archive);
	}
	Editor reopened(nullptr);
	reopened.Initialize();
	reopened.BeginLoad();
	project::ResourceComponent(reopened.GetResourceManager()).LoadJson(saved.str());
	project::GraphComponent(reopened.GetRenderManager().GraphData(), reopened.GetResourceManager(),
	                        reopened.GetRenderManager().Problems()).LoadJson(saved.str());
	reopened.FinishLoad();
	ASSERT_TRUE(reopened.GetRenderManager().GraphData());
	const auto* restored = reopened.GetRenderGraph().FindNode("probe");
	ASSERT_NE(restored, nullptr);
	EXPECT_NE(restored->FindInput("extraInput"), nullptr);

	EXPECT_EQ(editor.GetHistory().undo.size(), history + 1);
	editor.GetOperations().Undo();
	EXPECT_EQ(graph->FindNode("probe")->FindInput("extraInput"), nullptr);
	EXPECT_FALSE(hasDefinitionInput());
	editor.GetOperations().Redo();
	EXPECT_NE(graph->FindNode("probe")->FindInput("extraInput"), nullptr);
	EXPECT_TRUE(hasDefinitionInput());
}

// --- Code-edit gesture ------------------------------------------------------

TEST_F(ShaderControllerTest, UnchangedCodeGesturesLeaveHistoryEmpty)
{
	for (bool editThenRestore : { false, true })
	{
		SCOPED_TRACE(editThenRestore);
		m_eventBus.Enqueue(editor::event::ShaderEditBeginRequested{ ShaderUid(), kStage });
		if (editThenRestore)
		{
			m_eventBus.Enqueue(editor::event::ShaderCodeSetRequested{ ShaderUid(), kStage, "VERT_TEMP" });
			m_eventBus.Enqueue(editor::event::ShaderCodeSetRequested{ ShaderUid(), kStage, "VERT_V0" });
		}
		m_eventBus.Enqueue(editor::event::ShaderEditEndRequested{ ShaderUid(), kStage });
		Process();
		EXPECT_EQ(VertexUnit().code, "VERT_V0");
		EXPECT_FALSE(m_operations.CanUndo());
	}
}

TEST_F(ShaderControllerTest, EditingNeedsOnlyAPooledShaderUid)
{
	auto shader = m_resources.Load<RenderShader>("Unassigned", "v.vert.glsl", "f.frag.glsl");
	shader->GetStage(kStage).code = "original";
	const int uid = shader->GetObjectID();
	m_eventBus.Emit(editor::event::ShaderCodeSetRequested{uid, kStage, "uncompiled draft"});
	auto& draft = shader->GetStage(kStage);
	EXPECT_EQ(draft.code, "uncompiled draft");
	EXPECT_EQ(shader->GetStage(kStage).code, "uncompiled draft");
	m_operations.Undo();
	EXPECT_EQ(draft.code, "original");
	m_operations.Redo();
	EXPECT_EQ(draft.code, "uncompiled draft");
}

TEST_F(ShaderControllerTest, ControllersKeepGesturesPrivateWhileSharingPooledSource)
{
	EventQueue otherEvents;
	OperationManager otherOperations{otherEvents};
	ControllerContext otherContext{otherEvents, m_resources, otherOperations};
	ShaderController otherController;
	otherController.Init(otherContext);

	m_eventBus.Emit(editor::event::ShaderEditBeginRequested{ShaderUid(), kStage});
	m_eventBus.Emit(editor::event::ShaderCodeSetRequested{ShaderUid(), kStage, "first edit"});
	EXPECT_FALSE(m_operations.CanUndo());
	otherEvents.Emit(editor::event::ShaderEditingFinishRequested{});
	EXPECT_FALSE(otherOperations.CanUndo());
	EXPECT_FALSE(m_operations.CanUndo());
	m_eventBus.Emit(editor::event::ShaderEditingFinishRequested{});
	EXPECT_TRUE(m_operations.CanUndo());
	m_operations.Undo();
	EXPECT_EQ(VertexUnit().code, "VERT_V0");

	otherEvents.Emit(editor::event::ShaderCodeSetRequested{ShaderUid(), kStage, "second edit"});
	EXPECT_EQ(VertexUnit().code, "second edit");
	EXPECT_TRUE(otherOperations.CanUndo());
	otherOperations.Undo();
	EXPECT_EQ(VertexUnit().code, "VERT_V0");
}

TEST_F(ShaderControllerTest, CancellingEditingDiscardsOnlyPendingGesture)
{
	m_eventBus.Emit(editor::event::ShaderEditBeginRequested{ShaderUid(), kStage});
	m_eventBus.Emit(editor::event::ShaderCodeSetRequested{ShaderUid(), kStage, "unfinished source"});
	m_eventBus.Emit(editor::event::ShaderEditingCancelRequested{});
	m_eventBus.Emit(editor::event::ShaderEditingFinishRequested{});
	EXPECT_FALSE(m_operations.CanUndo());
	EXPECT_EQ(VertexUnit().code, "unfinished source");
	m_eventBus.Emit(editor::event::ShaderEditBeginRequested{ShaderUid(), kStage});
	m_eventBus.Emit(editor::event::ShaderCodeSetRequested{ShaderUid(), kStage, "next source"});
	m_eventBus.Emit(editor::event::ShaderEditingFinishRequested{});
	m_operations.Undo();
	EXPECT_EQ(VertexUnit().code, "unfinished source");
}

TEST_F(ShaderControllerTest, UncompiledCodeAndStructureSerializeFromPooledStage)
{
	m_eventBus.Emit(editor::event::ShaderCodeSetRequested{ShaderUid(), kStage, "invalid unfinished GLSL"});
	m_eventBus.Emit(editor::event::ShaderFieldAddRequested{ShaderUid(), kStage, ShaderSection::Uniforms, -1});
	m_eventBus.Emit(editor::event::ShaderFieldSetRequested{ShaderUid(), kStage, ShaderSection::Uniforms,
		0, -1, "name", "unfinishedUniform"});
	std::stringstream stream;
	{
		cereal::JSONOutputArchive out(stream);
		out(cereal::make_nvp("stage", VertexUnit()));
	}
	ShaderUnit restored;
	cereal::JSONInputArchive in(stream);
	in(cereal::make_nvp("stage", restored));
	EXPECT_EQ(restored.code, "invalid unfinished GLSL");
	ASSERT_EQ(restored.parsed.uniform_list.size(), 1u);
	EXPECT_EQ(restored.parsed.uniform_list.front().name, "unfinishedUniform");
}

// --- Discrete struct-field edit ---------------------------------------------

TEST_F(ShaderControllerTest, ShaderFieldRenameRecordsOnlyValidTargets)
{
	// fieldIndex out of range: VisitElement returns false, no op recorded.
	m_eventBus.Enqueue(editor::event::ShaderFieldSetRequested{
		ShaderUid(), kStage, ShaderSection::Attributes, /*fieldIndex*/ 5,
		/*subFieldIndex*/ -1, /*field*/ "name", /*value*/ "x" });
	Process();

	EXPECT_FALSE(m_operations.CanUndo());

	// Seed one attribute so there is a field to rename.
	VertexUnit().parsed.AB_list.push_back(
		S_IO{ 0, "orig", ParaType::FLOAT, "", Interp::Smooth });

	m_eventBus.Enqueue(editor::event::ShaderFieldSetRequested{
		ShaderUid(), kStage, ShaderSection::Attributes, /*fieldIndex*/ 0,
		/*subFieldIndex*/ -1, /*field*/ "name", /*value*/ "renamed" });
	Process();

	ASSERT_EQ(VertexUnit().parsed.AB_list.size(), 1u);
	EXPECT_EQ(VertexUnit().parsed.AB_list[0].name, "renamed");
	ASSERT_TRUE(m_operations.CanUndo());

	m_operations.Undo();
	EXPECT_EQ(VertexUnit().parsed.AB_list[0].name, "orig");

	m_operations.Redo();
	EXPECT_EQ(VertexUnit().parsed.AB_list[0].name, "renamed");
}

// Shader edit history preserves code, field edits and additions through serialization.
TEST_F(ShaderControllerTest, ShaderCode_Serialize_RoundTrip)
{
	std::unique_ptr<Operation> op = std::make_unique<SetShaderCodeOp>(
		ShaderUid(), kStage, "CODE_BEFORE", "CODE_AFTER");
	auto restored = RoundTrip(op);
	ASSERT_NE(dynamic_cast<SetShaderCodeOp*>(restored.get()), nullptr);
	auto ctx = OperationTestAccess::Context(m_eventBus);
	restored->Apply(ctx);
	EXPECT_EQ(VertexUnit().code, "CODE_AFTER");
	restored->Inverse()->Apply(ctx);
	EXPECT_EQ(VertexUnit().code, "CODE_BEFORE");
}

TEST_F(ShaderControllerTest, ShaderField_Serialize_RoundTrip)
{
	VertexUnit().parsed.AB_list.push_back(S_IO{0, "orig", ParaType::FLOAT, "", Interp::Smooth});
	std::unique_ptr<Operation> op = std::make_unique<SetShaderFieldOp>(
		ShaderUid(), kStage, ShaderSection::Attributes, 0, -1, "name",
		std::string("orig"), std::string("renamed"));
	auto restored = RoundTrip(op);
	ASSERT_NE(dynamic_cast<SetShaderFieldOp*>(restored.get()), nullptr);
	auto ctx = OperationTestAccess::Context(m_eventBus);
	restored->Apply(ctx);
	EXPECT_EQ(VertexUnit().parsed.AB_list[0].name, "renamed");
	restored->Inverse()->Apply(ctx);
	EXPECT_EQ(VertexUnit().parsed.AB_list[0].name, "orig");
}

TEST_F(ShaderControllerTest, ShaderAddition_Serialize_RoundTrip)
{
	std::unique_ptr<Operation> op = std::make_unique<InsertShaderElementOp>(
		ShaderUid(), kStage, ShaderSection::Attributes, -1, 0,
		S_IO{0, "new_attr", ParaType::FLOAT, "", Interp::Smooth});
	auto restored = RoundTrip(op);
	ASSERT_NE(dynamic_cast<InsertShaderElementOp*>(restored.get()), nullptr);
	auto ctx = OperationTestAccess::Context(m_eventBus);
	restored->Apply(ctx);
	EXPECT_EQ(VertexUnit().parsed.AB_list.size(), 1u);
	restored->Inverse()->Apply(ctx);
	EXPECT_EQ(VertexUnit().parsed.AB_list.size(), 0u);
}

// --- Multi-op undo over populated IR (real-app shapes) ----------------------

/**
 * @brief Seeds a realistic vertex IR: one attribute, one uniform, and two
 * struct definitions (each with two members) — the shape a real parse produces.
 */
void SeedRealisticIR(neurus::ShaderStruct& parsed)
{
	parsed.AB_list.push_back(
		S_IO{ 0, "aPosition", ParaType::VEC3, "vec3", Interp::Smooth });

	parsed.uniform_list.push_back(
		S_Uniform{ "uTime", ParaType::FLOAT, 1, 0, "", "float", "" });

	parsed.struct_def_list.push_back(
		S_StructDef{ 0, "LightData", {
			S_IO{ 0, "position", ParaType::VEC3, "vec3", Interp::Smooth },
			S_IO{ 1, "color",    ParaType::VEC3, "vec3", Interp::Smooth },
		}, "lights" });

	parsed.struct_def_list.push_back(
		S_StructDef{ 1, "Material", {
			S_IO{ 0, "albedo", ParaType::VEC3, "vec3", Interp::Smooth },
			S_IO{ 1, "roughness", ParaType::FLOAT, "float", Interp::Smooth },
		}, "mat" });
}

TEST_F(ShaderControllerTest, FieldReplayPreservesOtherPropertiesAndSource)
{
	SeedRealisticIR(VertexUnit().parsed);
	m_eventBus.Emit(editor::event::ShaderFieldSetRequested{
		ShaderUid(), kStage, ShaderSection::Attributes, 0, -1, "name", "renamed"});
	// Change unrelated state after capture to detect an accidental element/stage snapshot.
	VertexUnit().parsed.AB_list[0].location = 7;
	VertexUnit().parsed.AB_list[0].interpolation = Interp::Flat;
	VertexUnit().parsed.uniform_list[0].binding = 8;
	VertexUnit().code = "independent source";
	m_operations.Undo();
	EXPECT_EQ(VertexUnit().parsed.AB_list[0].name, "aPosition");
	m_operations.Redo();
	EXPECT_EQ(VertexUnit().parsed.AB_list[0].name, "renamed");
	EXPECT_EQ(VertexUnit().parsed.AB_list[0].location, 7);
	EXPECT_EQ(VertexUnit().parsed.AB_list[0].interpolation, Interp::Flat);
	EXPECT_EQ(VertexUnit().parsed.uniform_list[0].binding, 8);
	EXPECT_EQ(VertexUnit().code, "independent source");
	EXPECT_EQ(LiveVertexUnit().code, "independent source");
}

TEST_F(ShaderControllerTest, CodeGestureReplayPreservesUnrelatedStructure)
{
	SeedRealisticIR(VertexUnit().parsed);
	m_eventBus.Emit(editor::event::ShaderEditBeginRequested{ShaderUid(), kStage});
	m_eventBus.Emit(editor::event::ShaderCodeSetRequested{ShaderUid(), kStage, "first edit"});
	m_eventBus.Emit(editor::event::ShaderCodeSetRequested{ShaderUid(), kStage, "final edit"});
	m_eventBus.Emit(editor::event::ShaderEditEndRequested{ShaderUid(), kStage});
	VertexUnit().parsed.AB_list[0].name = "independent attribute";
	VertexUnit().parsed.Main = "independent main";
	m_operations.Undo();
	EXPECT_EQ(VertexUnit().code, "VERT_V0");
	EXPECT_FALSE(m_operations.CanUndo());
	m_operations.Redo();
	EXPECT_EQ(VertexUnit().code, "final edit");
	EXPECT_EQ(VertexUnit().parsed.AB_list[0].name, "independent attribute");
	EXPECT_EQ(VertexUnit().parsed.Main, "independent main");
}

TEST_F(ShaderControllerTest, TypeReplayRestoresEmptySpellingAndPairedEnum)
{
	SeedRealisticIR(VertexUnit().parsed);
	VertexUnit().parsed.AB_list[0].typeName.clear();
	VertexUnit().parsed.uniform_list[0].actualType.clear();
	for (const auto section : {ShaderSection::Attributes, ShaderSection::Uniforms})
	{
		SCOPED_TRACE(static_cast<int>(section));
		m_eventBus.Emit(editor::event::ShaderFieldSetRequested{ShaderUid(), kStage, section, 0, -1, "type", "vec4"});
		m_operations.Undo();
		EXPECT_TRUE(VertexUnit().parsed.AB_list[0].typeName.empty());
		EXPECT_EQ(VertexUnit().parsed.AB_list[0].type, ParaType::VEC3);
		EXPECT_TRUE(VertexUnit().parsed.uniform_list[0].actualType.empty());
		EXPECT_EQ(VertexUnit().parsed.uniform_list[0].type, ParaType::FLOAT);
		m_operations.Redo();
		if (section == ShaderSection::Attributes)
		{
			EXPECT_EQ(VertexUnit().parsed.AB_list[0].type, ParaType::VEC4);
			EXPECT_EQ(VertexUnit().parsed.AB_list[0].typeName, "vec4");
		}
		else
		{
			EXPECT_EQ(VertexUnit().parsed.uniform_list[0].type, ParaType::VEC4);
			EXPECT_EQ(VertexUnit().parsed.uniform_list[0].actualType, "vec4");
		}
		m_operations.Undo();
	}
}

TEST_F(ShaderControllerTest, TypePairSurvivesSerializedHistory)
{
	SeedRealisticIR(VertexUnit().parsed);
	std::unique_ptr<Operation> op = std::make_unique<SetShaderFieldOp>(
		ShaderUid(), kStage, ShaderSection::StructDefs, 1, 0, "type",
		std::pair{ParaType::VEC3, std::string{}}, std::pair{ParaType::CUSTOM, std::string("CustomType")});
	auto restored = RoundTrip(op);
	auto ctx = OperationTestAccess::Context(m_eventBus);
	restored->Apply(ctx);
	EXPECT_EQ(VertexUnit().parsed.struct_def_list[1].fields[0].type, ParaType::CUSTOM);
	EXPECT_EQ(VertexUnit().parsed.struct_def_list[1].fields[0].typeName, "CustomType");
	restored->Inverse()->Apply(ctx);
	EXPECT_EQ(VertexUnit().parsed.struct_def_list[1].fields[0].type, ParaType::VEC3);
	EXPECT_TRUE(VertexUnit().parsed.struct_def_list[1].fields[0].typeName.empty());
}

TEST_F(ShaderControllerTest, NestedInsertionReplayPreservesIndexValueAndNeighbors)
{
	SeedRealisticIR(VertexUnit().parsed);
	const S_IO inserted{4, "saved_member", ParaType::VEC4, "vec4", Interp::Flat};
	std::unique_ptr<Operation> op = std::make_unique<InsertShaderElementOp>(
		ShaderUid(), kStage, ShaderSection::StructDefs, 1, 1, inserted);
	auto restored = RoundTrip(op);
	auto ctx = OperationTestAccess::Context(m_eventBus);
	restored->Apply(ctx);
	auto& fields = VertexUnit().parsed.struct_def_list[1].fields;
	ASSERT_EQ(fields.size(), 3u);
	EXPECT_EQ(fields[1], inserted);
	EXPECT_EQ(fields[2].name, "roughness");
	fields[0].name = "independent neighbor";
	VertexUnit().parsed.struct_def_list[1].binding = 9;
	restored->Inverse()->Apply(ctx);
	ASSERT_EQ(fields.size(), 2u);
	EXPECT_EQ(fields[1].name, "roughness");
	restored->Apply(ctx);
	ASSERT_EQ(fields.size(), 3u);
	EXPECT_EQ(fields[1], inserted);
	EXPECT_EQ(fields[0].name, "independent neighbor");
	EXPECT_EQ(VertexUnit().parsed.struct_def_list[1].binding, 9);
}

TEST_F(ShaderControllerTest, NestedAdditionRedoUsesCapturedValue)
{
	SeedRealisticIR(VertexUnit().parsed);
	m_eventBus.Emit(editor::event::ShaderFieldAddRequested{ShaderUid(), kStage, ShaderSection::StructDefs, 1});
	const auto added = VertexUnit().parsed.struct_def_list[1].fields.back();
	m_operations.Undo();
	// A regenerated default would now choose a suffixed name instead of the saved one.
	VertexUnit().parsed.struct_def_list[1].fields[0].name = added.name;
	m_operations.Redo();
	ASSERT_EQ(VertexUnit().parsed.struct_def_list[1].fields.size(), 3u);
	EXPECT_EQ(VertexUnit().parsed.struct_def_list[1].fields[2], added);
}

TEST_F(ShaderControllerTest, NoOpAndInvalidFieldRequestsDoNotRecordHistory)
{
	SeedRealisticIR(VertexUnit().parsed);
	for (const auto& event : {
		editor::event::ShaderFieldSetRequested{ShaderUid(), kStage, ShaderSection::Attributes, 0, -1, "name", "aPosition"},
		editor::event::ShaderFieldSetRequested{ShaderUid(), kStage, ShaderSection::Attributes, 0, -1, "unknown", "value"},
		editor::event::ShaderFieldSetRequested{ShaderUid(), kStage, ShaderSection::Attributes, -1, -1, "name", "value"},
		editor::event::ShaderFieldSetRequested{ShaderUid(), kStage, ShaderSection::StructDefs, 0, 99, "name", "value"}})
		m_eventBus.Emit(event);
	m_eventBus.Emit(editor::event::ShaderFieldAddRequested{ShaderUid(), kStage, ShaderSection::StructDefs, 99});
	EXPECT_FALSE(m_operations.CanUndo());
	EXPECT_EQ(VertexUnit().parsed.AB_list[0].name, "aPosition");
	EXPECT_EQ(VertexUnit().parsed.struct_def_list[0].fields.size(), 2u);
}

TEST_F(ShaderControllerTest, FieldAdd_TwoDifferentStructDefs_UndoRestoresBoth)
{
	SeedRealisticIR(VertexUnit().parsed);
	auto& sd = VertexUnit().parsed.struct_def_list;
	const size_t a = sd[0].fields.size();
	const size_t b = sd[1].fields.size();

	// Add a member field to struct 0, then a member to struct 1.
	m_eventBus.Enqueue(editor::event::ShaderFieldAddRequested{ ShaderUid(), kStage, ShaderSection::StructDefs, 0 });
	m_eventBus.Enqueue(editor::event::ShaderFieldAddRequested{ ShaderUid(), kStage, ShaderSection::StructDefs, 1 });
	Process();

	ASSERT_EQ(sd[0].fields.size(), a + 1);
	ASSERT_EQ(sd[1].fields.size(), b + 1);

	m_operations.Undo();
	EXPECT_EQ(sd[1].fields.size(), b);
	EXPECT_EQ(sd[0].fields.size(), a + 1);

	m_operations.Undo();
	EXPECT_EQ(sd[0].fields.size(), a);
	EXPECT_FALSE(m_operations.CanUndo());
}

TEST_F(ShaderControllerTest, FieldAdd_MixedAdds_ThenCodeEdit_UndoKeepsWorking)
{
	SeedRealisticIR(VertexUnit().parsed);
	const size_t attrs = VertexUnit().parsed.AB_list.size();

	// Two adds in different sections, then a code-edit gesture on top.
	m_eventBus.Enqueue(editor::event::ShaderFieldAddRequested{ ShaderUid(), kStage, ShaderSection::Attributes, -1 });
	m_eventBus.Enqueue(editor::event::ShaderFieldAddRequested{ ShaderUid(), kStage, ShaderSection::Uniforms, -1 });
	Process();

	m_eventBus.Enqueue(editor::event::ShaderEditBeginRequested{ ShaderUid(), kStage });
	m_eventBus.Enqueue(editor::event::ShaderCodeSetRequested{ ShaderUid(), kStage, "VERT_V1" });
	m_eventBus.Enqueue(editor::event::ShaderEditEndRequested{ ShaderUid(), kStage });
	Process();
	ASSERT_EQ(VertexUnit().code, "VERT_V1");

	const int versionAfterEdit = VertexUnit().GetVersion();
	// Undo the code edit first (LIFO) — everything stays consistent.
	m_operations.Undo();
	EXPECT_EQ(VertexUnit().code, "VERT_V0");
	ASSERT_TRUE(m_operations.CanUndo());

	EXPECT_GT(VertexUnit().GetVersion(), versionAfterEdit);
	m_operations.Redo();
	EXPECT_EQ(VertexUnit().code, "VERT_V1");
	EXPECT_FALSE(m_operations.CanRedo());
	m_operations.Undo();

	// Then undo both adds.
	m_operations.Undo();
	EXPECT_EQ(VertexUnit().parsed.uniform_list.size(), 1u);
	m_operations.Undo();
	EXPECT_EQ(VertexUnit().parsed.AB_list.size(), attrs);
	EXPECT_FALSE(m_operations.CanUndo());
}

TEST_F(ShaderControllerTest, StructEdit_TypeEditOnRealisticIR_UndoRestores)
{
	SeedRealisticIR(VertexUnit().parsed);

	// Change the attribute's type from vec3 to vec4 (as the type combo delivers).
	m_eventBus.Enqueue(editor::event::ShaderFieldSetRequested{
		ShaderUid(), kStage, ShaderSection::Attributes, /*fieldIndex*/ 0,
		/*subFieldIndex*/ -1, /*field*/ "type", /*value*/ "vec4" });
	Process();

	ASSERT_EQ(VertexUnit().parsed.AB_list[0].typeName, "vec4");
	ASSERT_TRUE(m_operations.CanUndo());

	m_operations.Undo();
	EXPECT_EQ(VertexUnit().parsed.AB_list[0].typeName, "vec3");
	EXPECT_EQ(VertexUnit().parsed.AB_list[0].type, ParaType::VEC3);

	m_operations.Redo();
	EXPECT_EQ(VertexUnit().parsed.AB_list[0].typeName, "vec4");
}

TEST_F(ShaderControllerTest, StructEdit_StructMemberEdit_UndoRestores)
{
	SeedRealisticIR(VertexUnit().parsed);

	// Rename struct 0's member 1 (fieldIndex=struct, subFieldIndex=member).
	m_eventBus.Enqueue(editor::event::ShaderFieldSetRequested{
		ShaderUid(), kStage, ShaderSection::StructDefs, /*fieldIndex*/ 0,
		/*subFieldIndex*/ 1, /*field*/ "name", /*value*/ "diffuse" });
	Process();

	ASSERT_EQ(VertexUnit().parsed.struct_def_list[0].fields[1].name, "diffuse");
	ASSERT_TRUE(m_operations.CanUndo());

	m_operations.Undo();
	EXPECT_EQ(VertexUnit().parsed.struct_def_list[0].fields[1].name, "color");

	m_operations.Redo();
	EXPECT_EQ(VertexUnit().parsed.struct_def_list[0].fields[1].name, "diffuse");
}

// --- Real parsed IR (the app's actual shader shape) -------------------------

/**
 * @brief Parses the real gbuffer.vert.glsl from the res tree — the exact IR shape
 * the running app edits — then replays the user's reported scenario.
 */
TEST_F(ShaderControllerTest, FieldAdd_RealGbufferVert_AttributesAndPassOutputs_UndoRestores)
{
	// Load + parse the actual vertex shader the app ships with.
	const std::string path = std::string(TEST_SOURCE_DIR) + "/res/shaders/render/gbuffer.vert.glsl";
	std::ifstream file(path);
	ASSERT_TRUE(file.is_open()) << "cannot open " << path;
	std::stringstream ss;
	ss << file.rdbuf();

	auto parsed = ShaderParser::ParseShaderCode(ss.str(), ShaderType::VERTEX);
	VertexUnit().parsed = std::move(parsed);

	// Sanity: the real IR has populated attributes + pass outputs (both S_IO).
	const size_t attrs = VertexUnit().parsed.AB_list.size();
	const size_t pass  = VertexUnit().parsed.pass_list.size();
	ASSERT_GT(attrs, 0u);
	ASSERT_GT(pass, 0u);

	// The reported combo: one add into Attributes, one into Pass Outputs.
	m_eventBus.Enqueue(editor::event::ShaderFieldAddRequested{ ShaderUid(), kStage, ShaderSection::Attributes, -1 });
	m_eventBus.Enqueue(editor::event::ShaderFieldAddRequested{ ShaderUid(), kStage, ShaderSection::PassOutputs, -1 });
	Process();

	ASSERT_EQ(VertexUnit().parsed.AB_list.size(), attrs + 1);
	ASSERT_EQ(VertexUnit().parsed.pass_list.size(), pass + 1);

	// Undo the pass-output add, then the attribute add.
	m_operations.Undo();
	EXPECT_EQ(VertexUnit().parsed.pass_list.size(), pass);
	EXPECT_EQ(VertexUnit().parsed.AB_list.size(), attrs + 1);

	m_operations.Undo();
	EXPECT_EQ(VertexUnit().parsed.AB_list.size(), attrs);
	EXPECT_FALSE(m_operations.CanUndo());

	// The surviving entries are untouched — LIFO removal hit the right lists.
	EXPECT_EQ(VertexUnit().parsed.AB_list.front().name, "inPosition");
	EXPECT_EQ(VertexUnit().parsed.pass_list.front().name, "fragWorldPos");
}

// ---------------------------------------------------------------------------
// Create Shader undo/redo (ShaderLinkOp) - pool-preserving membership toggle
// ---------------------------------------------------------------------------

class ShaderCreateUndoTest : public ::testing::Test
{
protected:
	void SetUp() override
	{
		// Pooled mesh registered in a real scene (so the op's stored UID
		// resolves at replay) + a pooled RenderShader the restore handlers
		// relink by UID. Subscriptions mirror the editor::event::ObjectShaderSetRequested
		// assignment handler (editor::event::RenderInvalidated
		// omitted - not needed in a unit test).
		m_mesh = m_pool.Load<Mesh>();
		m_scene.UseMesh(m_mesh);
		m_shader = m_pool.Load<RenderShader>("MeshShader_1", "v.vert.glsl", "f.frag.glsl");

		m_eventBus.Subscribe<editor::event::ObjectShaderSetRequested>([this](const editor::event::ObjectShaderSetRequested& e) {
			auto mesh = m_pool.Get<Mesh>(e.objectUid);
			if (!mesh) return;
			mesh->SetObjShader(e.shaderId ? m_pool.Get<RenderShader>(e.shaderId) : nullptr);
		});
	}

	EventQueue m_eventBus;
	Scene m_scene;
	ResourceManager m_pool;
	OperationManager m_operations{ m_eventBus };
	std::shared_ptr<Mesh> m_mesh;
	std::shared_ptr<RenderShader> m_shader;
};

TEST_F(ShaderCreateUndoTest, UndoDropsRedoRelinksSamePooledShader)
{
	const int shaderId = m_shader->GetObjectID();

	// Mirror Editor::OnCreateShader: link the pooled shader, then record.
	m_mesh->SetObjShader(m_shader);
	std::unique_ptr<Operation> op = std::make_unique<ShaderLinkOp>(m_mesh->GetObjectID(), shaderId, true);
	auto restored = RoundTrip(op);
	ASSERT_NE(dynamic_cast<ShaderLinkOp*>(restored.get()), nullptr);
	EXPECT_EQ(restored->Label(), "Create Shader");
	m_operations.Submit(std::move(restored));

	EXPECT_EQ(m_mesh->o_shader.id(), shaderId);

	// Undo: reference dropped, pool keeps the shader.
	m_operations.Undo();
	EXPECT_FALSE(m_mesh->o_shader);
	EXPECT_EQ(m_mesh->o_shader.id(), 0);
	EXPECT_NE(m_pool.Get<RenderShader>(shaderId), nullptr);

	// Redo: same pooled shader relinked (no new pooled object minted).
	m_operations.Redo();
	ASSERT_TRUE(m_mesh->o_shader);
	EXPECT_EQ(m_mesh->o_shader.id(), shaderId);
	EXPECT_EQ(m_mesh->o_shader->GetObjectID(), shaderId);
}

TEST_F(ShaderCreateUndoTest, StaleMeshUidNoOps)
{
	// A mesh that no longer exists resolves to null and must no-op safely.
	m_operations.Submit(std::make_unique<ShaderLinkOp>(123456, m_shader->GetObjectID(), true));
	EXPECT_NO_THROW(m_operations.Undo());
	EXPECT_NO_THROW(m_operations.Redo());
	// Stacks advance like any other op (stale-UID no-op does not alter them);
	// the unresolved mesh is never linked.
	EXPECT_TRUE(m_operations.CanUndo());
	EXPECT_FALSE(m_operations.CanRedo());
	EXPECT_FALSE(m_mesh->o_shader);
	EXPECT_EQ(m_mesh->o_shader.id(), 0);
}

// --- Compile emits editor::event::ShaderCompiled (device-free: shaderc only, no GPU) --------

TEST_F(ShaderControllerTest, Compile_Success_EmitsShaderCompiledWithShaderId)
{
	// Real gbuffer source parses + compiles with shaderc alone (no device).
	std::shared_ptr<RenderShader> shader = ShaderLibrary::LoadRenderShader(
		"CompileEmitShader",
		"res/shaders/render/gbuffer.vert.glsl",
		"res/shaders/render/gbuffer.frag.glsl");
	ASSERT_NE(shader, nullptr);
	const int shaderId = m_resources.Register(shader);
	m_mesh->o_shader = std::move(shader);

	bool fired = false;
	int captured = -1;
	m_eventBus.Subscribe<editor::event::ShaderCompiled>([&](const editor::event::ShaderCompiled& e) {
		fired = true;
		captured = e.shaderObjectId;
	});

	// unitType 1 regenerates GLSL from the parsed IR, then compiles.
	m_eventBus.Enqueue(editor::intent::CompileShaderUnit{ ShaderUid(), kVertex, 1, nullptr });
	Process();

	// The emit is what this asserts: delete publication in OnUnitCompile and
	// this fails. The payload must be the SHADER's id, not the mesh UID.
	EXPECT_TRUE(fired);
	EXPECT_EQ(captured, shaderId);
	EXPECT_NE(captured, MeshObj());
}

TEST_F(ShaderControllerTest, Compile_Failure_DoesNotEmitShaderCompiled)
{
	// Seed an attribute with a bogus GLSL type so the regenerated source is
	// rejected by shaderc: Compile returns empty SPIR-V and nothing is emitted.
	// The type must be CUSTOM for the generator to emit `typeName` verbatim -
	// ShaderGenerator.cpp:64 falls back to ParseType(type) for every builtin,
	// so a bogus name on a VEC3 would be discarded and the source would compile.
	auto shader = m_resources.Load<RenderShader>("BadCompileShader", "v.vert.glsl", "f.frag.glsl");
	shader->GetStage(ShaderType::VERTEX).parsed.AB_list.push_back(
		S_IO{ 0, "bad", ParaType::CUSTOM, "not_a_glsl_type", Interp::Smooth });
	m_mesh->o_shader = shader;

	bool fired = false;
	m_eventBus.Subscribe<editor::event::ShaderCompiled>([&](const editor::event::ShaderCompiled&) { fired = true; });

	m_eventBus.Enqueue(editor::intent::CompileShaderUnit{ ShaderUid(), kVertex, 1, nullptr });
	Process();

	EXPECT_FALSE(fired);
}

// --- Shader-keyed unit edits (script path) ---------------------------------

TEST_F(ShaderControllerTest, UnitCodeSetRecordsOneOpAndUndoRestores)
{
	m_eventBus.Emit(editor::intent::SetShaderUnitCode{ ShaderUid(), kVertex, "VERT_V1" });
	EXPECT_EQ(LiveVertexUnit().code, "VERT_V1");
	const int version = LiveVertexUnit().GetVersion();

	m_operations.Undo();
	EXPECT_EQ(LiveVertexUnit().code, "VERT_V0");
	EXPECT_EQ(LiveVertexUnit().GetVersion(), version + 1);
}

TEST_F(ShaderControllerTest, UnitStructSetReplacesTheWholeIr)
{
	ShaderStruct ir = LiveVertexUnit().parsed;
	ir.SetUni(ParaType::FLOAT, 1, "u_time", 2);
	m_eventBus.Emit(editor::intent::SetShaderUnitStruct{ ShaderUid(), kVertex, ir });
	ASSERT_EQ(LiveVertexUnit().parsed.uniform_list.size(), 1u);
	EXPECT_EQ(LiveVertexUnit().parsed.uniform_list[0].name, "u_time");
}

TEST_F(ShaderControllerTest, UnitCompilePublishesOnlySuccessfulCode)
{
	int published = 0;
	m_eventBus.Subscribe<editor::event::ShaderCompiled>([&](const editor::event::ShaderCompiled&) { ++published; });
	for (bool valid : { false, true })
	{
		SCOPED_TRACE(valid);
		const char* code = valid ? "#version 450\nvoid main() { gl_Position = vec4(0.0); }\n" : "this is not glsl";
		m_eventBus.Emit(editor::intent::SetShaderUnitCode{ShaderUid(), kVertex, code});
		ShaderCompileResult result;
		auto& logs = LogBuffer::instance();
		const auto beforeCompile = logs.HeadSeq();
		m_eventBus.Emit(editor::intent::CompileShaderUnit{ShaderUid(), kVertex, 0, &result});
		EXPECT_EQ(result.ok, valid) << result.error;
		EXPECT_EQ(result.error.empty(), valid);
		EXPECT_EQ(published, valid ? 1 : 0);
		EXPECT_EQ(LiveVertexUnit().compileError, result.error);
		int failures = 0;
		for (auto seq = beforeCompile + 1; seq <= logs.HeadSeq(); ++seq)
		{
			LogEntry entry;
			if (!logs.BySeq(seq, entry)
			    || entry.message.find("[ShaderController] Shader compile failed:") == std::string::npos)
				continue;
			++failures;
			EXPECT_EQ(entry.level, LogLevel::Error);
			EXPECT_NE(entry.message.find("shader=" + std::to_string(ShaderUid())), std::string::npos);
			EXPECT_NE(entry.message.find("stage=" + ShaderData::TypeToString(kStage)), std::string::npos);
			EXPECT_NE(entry.message.find(result.error), std::string::npos);
		}
		EXPECT_EQ(failures, valid ? 0 : 1);
	}
	EXPECT_FALSE(LiveVertexUnit().spv.empty());
}

TEST_F(ShaderControllerTest, ComputeShaderUnitCompileNotifiesGraphConsumers)
{
	auto compute = m_resources.Load<ComputeShader>(
		"TestCompute", "res/shaders/compute/dummy.comp.glsl");
	ASSERT_TRUE(compute);
	ASSERT_TRUE(compute->ParseAndGenerate());
	const int shaderUid = compute->GetObjectID();

	const int stage = static_cast<int>(ShaderType::COMPUTE);
	const std::string edited =
		compute->GetStage(ShaderType::COMPUTE).code + "\n// edited";
	m_eventBus.Emit(editor::intent::SetShaderUnitCode{ shaderUid, stage, edited });
	EXPECT_EQ(compute->GetStage(ShaderType::COMPUTE).code, edited);

	bool fired = false;
	m_eventBus.Subscribe<editor::event::ShaderCompiled>([&](const editor::event::ShaderCompiled&) { fired = true; });

	ShaderCompileResult result;
	m_eventBus.Emit(editor::intent::CompileShaderUnit{ shaderUid, stage, 0, &result });
	EXPECT_TRUE(result.ok) << result.error;
	EXPECT_TRUE(fired);
	EXPECT_FALSE(compute->GetStage(ShaderType::COMPUTE).spv.empty());
}

TEST(PassShaderEditing, MaterializedPrimaryShadersPreserveShaderPassInterfaces)
{
	BuiltInRenderData catalog;
	for (const auto& pass : kPassKinds)
	{
		if (pass.shaders.empty()) continue; // Camera is a resource source, not a shader pass.
		SCOPED_TRACE(std::string(pass.name));
		const auto builtIn = catalog.ShaderFor(pass.shaders.front().name);
		const auto editable = catalog.CreatePassShader(pass.name, "editable");
		EXPECT_NE(editable.get(), builtIn.get());
		EXPECT_EQ(editable->GetObjectID(), -1);
		EXPECT_NO_THROW(neurus::ValidatePassShader(pass.name, *editable, catalog));
	}
}

TEST(PassShaderEditing, RejectsIncompatibleCompiledInterfacesAndAcceptsRenamedImage)
{
	BuiltInRenderData catalog;
	const auto original = catalog.ShaderFor(FindPassKind("ComposePass")->shaders.front().name);
	ASSERT_TRUE(original);
	const auto originalCode = original->GetStage(ShaderType::COMPUTE).code;
	const auto shader = catalog.CreatePassShader("ComposePass", "editable");
	EXPECT_THROW(neurus::ValidatePassShader("GeometryPass", *shader, catalog), std::invalid_argument);
	auto& compute = shader->GetStage(ShaderType::COMPUTE);
	const auto source = compute.code;
	auto edit = [&](std::string_view before, std::string_view after) {
		compute.code = source;
		size_t pos = 0;
		while ((pos = compute.code.find(before, pos)) != std::string::npos)
		{
			compute.code.replace(pos, before.size(), after);
			pos += after.size();
		}
		ASSERT_NE(compute.code, source);
		ShaderLibrary::CompileEditedUnit(compute, ShaderType::COMPUTE, "editable", false);
	};
	edit("outputComposed", "tintedOutput");
	EXPECT_NO_THROW(neurus::ValidatePassShader("ComposePass", *shader, catalog));
	edit("local_size_x = 16", "local_size_x = 8");
	EXPECT_THROW(neurus::ValidatePassShader("ComposePass", *shader, catalog), std::invalid_argument);
	edit("local_size_x = 16", "local_size_x = 16 / 2");
	EXPECT_THROW(neurus::ValidatePassShader("ComposePass", *shader, catalog), std::invalid_argument);
	edit("rgba16f", "rgba32f");
	EXPECT_THROW(neurus::ValidatePassShader("ComposePass", *shader, catalog), std::invalid_argument);
	edit("float gamma;", "layout(offset = 16) float gamma;");
	EXPECT_THROW(neurus::ValidatePassShader("ComposePass", *shader, catalog), std::invalid_argument);
	edit("binding = 0", "set = 1, binding = 0");
	EXPECT_THROW(neurus::ValidatePassShader("ComposePass", *shader, catalog), std::invalid_argument);
	EXPECT_EQ(original->GetStage(ShaderType::COMPUTE).code, originalCode);
}

TEST(PassShaderEditing, RejectsChangedBuiltInPortContract)
{
	BuiltInRenderData catalog;
	const auto shader = catalog.CreatePassShader("ComposePass", "editable");
	auto& compute = shader->GetStage(ShaderType::COMPUTE);
	const auto source = compute.code;

	// Move the input sampler to another binding. The name and type are unchanged,
	// so only the descriptor role differs: the port-contract check must reject it.
	const std::string before = "binding = 0";
	const std::string after  = "binding = 4";
	std::string edited = source;
	size_t pos = 0;
	while ((pos = edited.find(before, pos)) != std::string::npos)
	{
		edited.replace(pos, before.size(), after);
		pos += after.size();
	}
	ASSERT_NE(edited, source);
	compute.code = edited;
	ShaderLibrary::CompileEditedUnit(compute, ShaderType::COMPUTE, "editable", false);

	try
	{
		neurus::ValidatePassShader("ComposePass", *shader, catalog);
		FAIL() << "expected a changed descriptor binding to break the port contract";
	}
	catch (const std::invalid_argument& error)
	{
		const std::string message = error.what();
		EXPECT_NE(message.find("port contract"), std::string::npos) << message;
	}
}

TEST_F(ShaderControllerTest, ScriptCodeEditsDeferAstUntilCompile)
{
	const std::string before = "#version 450\nlayout(location=0) in vec3 position; void main() { gl_Position = vec4(position, 1.0); }";
	const std::string after = "#version 450\nlayout(location=1) in vec3 normal; void main() { gl_Position = vec4(normal, 1.0); }";
	VertexUnit().code = before;
	VertexUnit().parsed = ShaderParser::ParseShaderStructure(before);
	CreateVertexGraph();
	VertexUnit().spv = {0x07230203, 42};
	const auto bytecode = VertexUnit().spv;
	m_eventBus.Emit(editor::intent::SetShaderUnitCode{ShaderUid(), kVertex, after});
	ASSERT_TRUE(VertexUnit().parsed.ast.error.empty()) << VertexUnit().parsed.ast.error;
	ASSERT_EQ(VertexUnit().parsed.AB_list.size(), 1u);
	EXPECT_EQ(VertexUnit().parsed.AB_list.front().name, "position");
	EXPECT_TRUE(VertexUnit().parsed.ast.tree.empty());
	EXPECT_TRUE(VertexUnit().compileDirty);
	EXPECT_EQ(VertexUnit().spv, bytecode);
	m_operations.Undo();
	EXPECT_EQ(VertexUnit().code, before);
	ASSERT_EQ(VertexUnit().parsed.AB_list.size(), 1u);
	EXPECT_EQ(VertexUnit().parsed.AB_list.front().name, "position");
	m_operations.Redo();
	EXPECT_EQ(VertexUnit().parsed.AB_list.front().name, "position");
	m_eventBus.Emit(editor::intent::SetShaderUnitCode{ShaderUid(), kVertex, "void main( incomplete"});
	EXPECT_TRUE(VertexUnit().parsed.ast.error.empty());
	EXPECT_TRUE(VertexUnit().parsed.ast.tree.empty());
	EXPECT_EQ(VertexUnit().parsed.AB_list.front().name, "position");
	EXPECT_EQ(VertexUnit().spv, bytecode);
	ShaderCompileResult failed;
	m_eventBus.Emit(editor::intent::CompileShaderUnit{ShaderUid(), kVertex, 0, &failed});
	EXPECT_FALSE(failed.ok);
	EXPECT_TRUE(VertexUnit().compileDirty);
	EXPECT_EQ(VertexUnit().spv, bytecode);
	m_eventBus.Emit(editor::intent::SetShaderUnitCode{ShaderUid(), kVertex, after});
	ShaderCompileResult result;
	m_eventBus.Emit(editor::intent::CompileShaderUnit{ShaderUid(), kVertex, 0, &result});
	EXPECT_TRUE(result.ok) << result.error;
	EXPECT_FALSE(VertexUnit().compileDirty);
	ASSERT_EQ(VertexUnit().parsed.AB_list.size(), 1u);
	EXPECT_EQ(VertexUnit().parsed.AB_list.front().name, "normal");
}

TEST_F(ShaderControllerTest, VariableTagEditUsesNodeOperationAndUndo)
{
	const std::string source = "#version 450\nlayout(location=0) in float x; "
		"layout(location=0) out float y; void main(){ float gain=x*2.0; y=gain; gl_Position=vec4(0.0); }";
	m_eventBus.Emit(editor::event::ShaderCodeSetRequested{ShaderUid(), kStage, source});
	CreateVertexGraph();
	m_operations.Clear();
	const auto tagged = std::ranges::find_if(VertexUnit().graph->nodes, [](const auto& node) {
		return node->data.variableTag == "gain";
	});
	ASSERT_NE(tagged, VertexUnit().graph->nodes.end());
	const auto nodeId = (*tagged)->data.id;
	ShaderGraphEdit rename;
	rename.kind = ShaderGraphEditKind::SetParameter;
	rename.function = (*tagged)->data.function;
	rename.node = nodeId;
	rename.parameter = "variableTag";
	rename.value = "scaled";
	m_eventBus.Emit(editor::event::ShaderGraphEditRequested{ShaderUid(), kStage, VertexUnit().GetVersion(), rename});
	ASSERT_EQ(VertexUnit().graph->Find(nodeId)->data.variableTag, "scaled");
	EXPECT_EQ(VertexUnit().code, source);
	ASSERT_NE(dynamic_cast<ShaderGraphNodeOp*>(RoundTrip(m_operations.GetUndoStack().back()).get()), nullptr);
	m_operations.Undo();
	EXPECT_EQ(VertexUnit().graph->Find(nodeId)->data.variableTag, "gain");
	m_operations.Redo();
	EXPECT_EQ(VertexUnit().graph->Find(nodeId)->data.variableTag, "scaled");
}

TEST_F(ShaderControllerTest, ShaderNodeWidthIsLayoutOnlyAndUndoable)
{
	const std::string source = "#version 450\nlayout(location=0) in float x; "
		"layout(location=0) out float y; void main(){ y=x*2.0; gl_Position=vec4(0.0); }";
	m_eventBus.Emit(editor::event::ShaderCodeSetRequested{ShaderUid(), kStage, source});
	CreateVertexGraph();
	m_operations.Clear();
	const auto node = std::ranges::find_if(VertexUnit().graph->nodes, [](const auto& candidate) {
		return candidate->data.kind == ShaderNodeKind::Math;
	});
	ASSERT_NE(node, VertexUnit().graph->nodes.end());
	const auto id = (*node)->data.id;
	const auto authored = VertexUnit().graphAuthored;
	const auto compileDirty = VertexUnit().compileDirty;
	ShaderGraphEdit resize;
	resize.kind = ShaderGraphEditKind::Resize;
	resize.function = (*node)->data.function;
	resize.node = id;
	resize.width = 320.0f;
	m_eventBus.Emit(editor::event::ShaderGraphEditRequested{ShaderUid(), kStage, VertexUnit().GetVersion(), resize});
	ASSERT_EQ(VertexUnit().graph->Find(id)->data.width, 320.0f);
	EXPECT_EQ(VertexUnit().code, source);
	EXPECT_EQ(VertexUnit().graphAuthored, authored);
	EXPECT_EQ(VertexUnit().compileDirty, compileDirty);
	EXPECT_EQ(ShaderGraphData::Deserialize(VertexUnit().graph->Serialize())->Find(id)->data.width, 320.0f);
	ASSERT_NE(dynamic_cast<SetShaderGraphNodeWidthOp*>(RoundTrip(m_operations.GetUndoStack().back()).get()), nullptr);
	m_operations.Undo();
	EXPECT_EQ(VertexUnit().graph->Find(id)->data.width, 0.0f);
	m_operations.Redo();
	EXPECT_EQ(VertexUnit().graph->Find(id)->data.width, 320.0f);
	const auto beforeLeft = VertexUnit().graph->Find(id)->data;
	resize.width = 360.0f;
	resize.moveLeft = true;
	resize.x = beforeLeft.x - 40.0f;
	resize.y = beforeLeft.y;
	m_eventBus.Emit(editor::event::ShaderGraphEditRequested{ShaderUid(), kStage, VertexUnit().GetVersion(), resize});
	const auto& left = VertexUnit().graph->Find(id)->data;
	EXPECT_EQ(left.width, 360.0f);
	EXPECT_EQ(left.x, beforeLeft.x - 40.0f);
	EXPECT_TRUE(left.positioned);
	m_operations.Undo();
	EXPECT_EQ(VertexUnit().graph->Find(id)->data, beforeLeft);
	m_operations.Redo();
	EXPECT_EQ(VertexUnit().graph->Find(id)->data.width, 360.0f);
	EXPECT_EQ(VertexUnit().graph->Find(id)->data.x, beforeLeft.x - 40.0f);
}

TEST_F(ShaderControllerTest, SemanticGraphDraftDefersAnalysisUntilCompile)
{
	const std::string source = "#version 450\nlayout(location=0) in float x; "
		"layout(location=0) out float y; void main(){ y=x*2.0; gl_Position=vec4(0.0); }";
	m_eventBus.Emit(editor::event::ShaderCodeSetRequested{ShaderUid(), kStage, source});
	CreateVertexGraph();
	m_operations.Clear();
	ASSERT_TRUE(VertexUnit().graph);
	const auto constant = std::ranges::find_if(VertexUnit().graph->nodes, [](const auto& node) {
		return node->data.kind == ShaderNodeKind::Math && std::ranges::any_of(node->inputs,
			[](const auto& input) { return input->data.defaultValue == "2.0"; });
	});
	ASSERT_NE(constant, VertexUnit().graph->nodes.end());
	const auto nodeId = (*constant)->data.id;
	const auto function = (*constant)->data.function;
	const auto defaultInput = std::ranges::find_if((*constant)->inputs,
		[](const auto& input) { return input->data.defaultValue == "2.0"; });
	ASSERT_NE(defaultInput, (*constant)->inputs.end());
	const auto inputId = (*defaultInput)->data.id;
	ShaderGraphEdit move;
	move.kind = ShaderGraphEditKind::Move; move.function = function; move.node = nodeId;
	move.x = 321.0f; move.y = 123.0f;
	m_eventBus.Emit(editor::event::ShaderGraphEditRequested{ShaderUid(), kStage, VertexUnit().GetVersion(), move});
	EXPECT_EQ(VertexUnit().code, source);
	ASSERT_EQ(VertexUnit().graph->Find(nodeId)->data.x, 321.0f);
	ASSERT_NE(dynamic_cast<SetShaderGraphNodePositionOp*>(RoundTrip(m_operations.GetUndoStack().back()).get()), nullptr);

	ShaderGraphEdit change;
	change.kind = ShaderGraphEditKind::SetDefault; change.function = function; change.node = nodeId;
	change.input = inputId; change.value = "4.0";
	const auto oldVersion = VertexUnit().GetVersion();
	m_eventBus.Emit(editor::event::ShaderGraphEditRequested{ShaderUid(), kStage, oldVersion, change});
	ASSERT_TRUE(VertexUnit().graphAuthored);
	ASSERT_TRUE(VertexUnit().graphError.empty()) << VertexUnit().graphError;
	const auto authored = VertexUnit().graph->Serialize();
	const auto generated = VertexUnit().code;
	change.value = "9.0";
	m_eventBus.Emit(editor::event::ShaderGraphEditRequested{ShaderUid(), kStage, oldVersion, change});
	EXPECT_EQ(VertexUnit().graph->Serialize(), authored);
	m_eventBus.Emit(editor::event::ShaderCodeSetRequested{ShaderUid(), kStage, "unfinished code"});
	EXPECT_FALSE(VertexUnit().graphAuthored);
	EXPECT_TRUE(VertexUnit().graph);
	EXPECT_TRUE(VertexUnit().parsed.ast.error.empty());
	EXPECT_TRUE(VertexUnit().parsed.ast.tree.empty());
	EXPECT_TRUE(VertexUnit().compileDirty);
	m_operations.Undo();
	ASSERT_TRUE(VertexUnit().graph);
	EXPECT_FALSE(VertexUnit().graphAuthored);
	EXPECT_EQ(VertexUnit().code, generated);
	EXPECT_TRUE(VertexUnit().parsed.ast.tree.empty());
	ShaderCompileResult rebuilt;
	m_eventBus.Emit(editor::intent::CompileShaderUnit{ShaderUid(), static_cast<int>(kStage), 0, &rebuilt});
	ASSERT_TRUE(rebuilt.ok) << rebuilt.error;
	EXPECT_FALSE(VertexUnit().compileDirty);
	const auto reparsed = VertexUnit().graph->Serialize();

	const auto math = std::ranges::find_if(VertexUnit().graph->nodes, [](const auto& node) {
		return node->data.kind == ShaderNodeKind::Math;
	});
	ASSERT_NE(math, VertexUnit().graph->nodes.end());
	ShaderGraphEdit disconnect;
	disconnect.kind = ShaderGraphEditKind::Disconnect; disconnect.function = function;
	disconnect.node = (*math)->data.id; disconnect.input = (*math)->inputs.front()->data.id;
	m_eventBus.Emit(editor::event::ShaderGraphEditRequested{ShaderUid(), kStage, VertexUnit().GetVersion(), disconnect});
	ASSERT_TRUE(VertexUnit().graphError.empty());
	EXPECT_TRUE(VertexUnit().compileDirty);
	EXPECT_EQ(VertexUnit().code, generated);
	ASSERT_NE(dynamic_cast<ShaderGraphConnectionOp*>(RoundTrip(m_operations.GetUndoStack().back()).get()), nullptr);
	ShaderCompileResult failed;
	m_eventBus.Emit(editor::intent::CompileShaderUnit{ShaderUid(), static_cast<int>(kStage), 0, &failed});
	EXPECT_FALSE(failed.ok);
	EXPECT_FALSE(failed.error.empty());
	EXPECT_TRUE(VertexUnit().compileDirty);
	std::stringstream stream;
	{ cereal::JSONOutputArchive output(stream); output(VertexUnit()); }
	ShaderUnit restored;
	{ cereal::JSONInputArchive input(stream); input(restored); }
	ASSERT_TRUE(restored.graph);
	EXPECT_TRUE(restored.graphAuthored);
	EXPECT_EQ(restored.graph->Serialize(), VertexUnit().graph->Serialize());
	EXPECT_EQ(restored.graphError, VertexUnit().graphError);
	EXPECT_THROW(ShaderLibrary::CompileEditedUnit(restored, kStage, "incomplete", false), std::invalid_argument);
	m_operations.Undo();
	EXPECT_TRUE(VertexUnit().graphError.empty());
	EXPECT_EQ(VertexUnit().graph->Serialize(), reparsed);
}

TEST_F(ShaderControllerTest, SemanticGraphNodeAddRemoveAndSerializedHistoryApplyOnce)
{
	const std::string source = "#version 450\nvoid main(){gl_Position=vec4(0.0);}";
	m_eventBus.Emit(editor::event::ShaderCodeSetRequested{ShaderUid(), kStage, source});
	CreateVertexGraph();
	m_operations.Clear();
	ASSERT_TRUE(VertexUnit().graph);
	const auto initial = VertexUnit().graph->nodes.size();
	ShaderGraphEdit add;
	add.kind = ShaderGraphEditKind::Add; add.function = VertexUnit().graph->functions.front().id;
	add.nodeKind = ShaderNodeKindName(ShaderNodeKind::Constant); add.value = "float";
	m_eventBus.Emit(editor::event::ShaderGraphEditRequested{ShaderUid(), kStage, VertexUnit().GetVersion(), add});
	ASSERT_EQ(VertexUnit().graph->nodes.size(), initial + 1);
	const auto added = VertexUnit().graph->nodes.back()->data.id;
	ASSERT_EQ(m_operations.GetUndoStack().size(), 1u);
	auto restored = RoundTrip(m_operations.GetUndoStack().back());
	m_operations.Undo();
	EXPECT_EQ(VertexUnit().graph->nodes.size(), initial);
	m_operations.Redo();
	EXPECT_EQ(VertexUnit().graph->nodes.size(), initial + 1);
	ShaderGraphEdit remove;
	remove.kind = ShaderGraphEditKind::Remove; remove.function = add.function; remove.node = added;
	m_eventBus.Emit(editor::event::ShaderGraphEditRequested{ShaderUid(), kStage, VertexUnit().GetVersion(), remove});
	EXPECT_EQ(VertexUnit().graph->nodes.size(), initial);
	m_operations.Undo();
	EXPECT_EQ(VertexUnit().graph->nodes.size(), initial + 1);
	ASSERT_TRUE(restored);
	auto context = OperationTestAccess::Context(m_eventBus);
	restored->Inverse()->Apply(context);
	EXPECT_EQ(VertexUnit().graph->nodes.size(), initial);
	restored->Apply(context);
	EXPECT_EQ(VertexUnit().graph->nodes.size(), initial + 1);
}

TEST_F(ShaderControllerTest, LoopZoneHistoryKeepsFunctionRootsDistinct)
{
	const std::string source = "#version 450\n"
		"float helper(float x){return x*2.0;} "
		"void main(){gl_Position=vec4(helper(1.0));}";
	m_eventBus.Emit(editor::event::ShaderCodeSetRequested{ShaderUid(), kStage, source});
	CreateVertexGraph();
	m_operations.Clear();
	ASSERT_TRUE(VertexUnit().graph);
	const auto main = std::ranges::find(VertexUnit().graph->functions, "main", &ShaderGraphFunction::name);
	const auto helper = std::ranges::find(VertexUnit().graph->functions, "helper", &ShaderGraphFunction::name);
	ASSERT_NE(main, VertexUnit().graph->functions.end());
	ASSERT_NE(helper, VertexUnit().graph->functions.end());
	ASSERT_TRUE(main->editable) << main->diagnostic;
	const auto function = main->id;
	const auto foundHelperRoot = std::ranges::find_if(VertexUnit().graph->regions, [&](const auto& region) {
		return region.function == helper->id && region.id == "root";
	});
	ASSERT_NE(foundHelperRoot, VertexUnit().graph->regions.end());
	const auto helperRoot = *foundHelperRoot;
	const auto original = VertexUnit().graph->Serialize();
	ShaderGraphEdit add;
	add.kind = ShaderGraphEditKind::AddLoopZone;
	add.function = function;
	add.region = "root";
	m_eventBus.Emit(editor::event::ShaderGraphEditRequested{ShaderUid(), kStage, VertexUnit().GetVersion(), add});
	ASSERT_EQ(VertexUnit().graph->loops.size(), 1u);
	ASSERT_TRUE(VertexUnit().graphError.empty()) << VertexUnit().graphError;
	ASSERT_EQ(m_operations.GetUndoStack().size(), 1u);
	ASSERT_NE(dynamic_cast<NamedCompositeOp*>(RoundTrip(m_operations.GetUndoStack().back()).get()), nullptr);
	const auto authored = VertexUnit().graph->Serialize();
	const auto code = VertexUnit().code;
	m_operations.Undo();
	ASSERT_TRUE(m_operations.CanRedo());
	EXPECT_EQ(VertexUnit().graph->Serialize(), original);
	EXPECT_EQ(VertexUnit().code, source);
	m_operations.Redo();
	EXPECT_EQ(VertexUnit().graph->Serialize(), authored);
	EXPECT_EQ(VertexUnit().code, code);
	const auto root = std::ranges::find_if(VertexUnit().graph->regions, [&](const auto& region) {
		return region.function == helperRoot.function && region.id == helperRoot.id;
	});
	ASSERT_NE(root, VertexUnit().graph->regions.end());
	EXPECT_EQ(*root, helperRoot);
	ShaderGraphEdit addSlot;
	addSlot.kind = ShaderGraphEditKind::AddLoopSlot;
	addSlot.function = function;
	addSlot.loopId = VertexUnit().graph->loops.front().id;
	addSlot.slotName = "accum";
	addSlot.slotType = "float";
	m_eventBus.Emit(editor::event::ShaderGraphEditRequested{ShaderUid(), kStage, VertexUnit().GetVersion(), addSlot});
	ASSERT_EQ(VertexUnit().graph->loops.front().carried.size(), 2u);
	const auto withSlot = VertexUnit().graph->Serialize();
	ASSERT_NE(dynamic_cast<NamedCompositeOp*>(RoundTrip(m_operations.GetUndoStack().back()).get()), nullptr);
	m_operations.Undo();
	EXPECT_EQ(VertexUnit().graph->Serialize(), authored);
	m_operations.Redo();
	EXPECT_EQ(VertexUnit().graph->Serialize(), withSlot);
	ShaderGraphEdit remove;
	remove.kind = ShaderGraphEditKind::RemoveLoopZone;
	remove.function = function;
	remove.loopId = VertexUnit().graph->loops.front().id;
	m_eventBus.Emit(editor::event::ShaderGraphEditRequested{ShaderUid(), kStage, VertexUnit().GetVersion(), remove});
	ASSERT_TRUE(VertexUnit().graph->loops.empty());
	m_operations.Undo();
	EXPECT_TRUE(VertexUnit().graph->Serialize() == withSlot);
}

TEST_F(ShaderControllerTest, StructureEditsPreserveAuthoredGraphSourcesAcrossDeclarationRemovalAndRename)
{
	const std::string source = "#version 450\nlayout(binding=0) uniform Unused {float value;} unusedBlock; "
		"layout(push_constant) uniform Params {float scale;} pc; "
		"void main(){gl_Position=vec4(pc.scale*2.0);}";
	m_eventBus.Emit(editor::event::ShaderCodeSetRequested{ShaderUid(), kStage, source});
	CreateVertexGraph();
	m_operations.Clear();
	ASSERT_TRUE(VertexUnit().graph);
	const auto constant = std::ranges::find_if(VertexUnit().graph->nodes, [](const auto& node) {
		return node->data.kind == ShaderNodeKind::Math && std::ranges::any_of(node->inputs,
			[](const auto& input) { return !input->data.defaultValue.empty(); });
	});
	ASSERT_NE(constant, VertexUnit().graph->nodes.end());
	const auto input = std::ranges::find_if((*constant)->inputs,
		[](const auto& socket) { return !socket->data.defaultValue.empty(); });
	ASSERT_NE(input, (*constant)->inputs.end());
	ShaderGraphEdit change;
	change.kind = ShaderGraphEditKind::SetDefault; change.function = (*constant)->data.function;
	change.node = (*constant)->data.id; change.input = (*input)->data.id; change.value = "3.0";
	m_eventBus.Emit(editor::event::ShaderGraphEditRequested{ShaderUid(), kStage, VertexUnit().GetVersion(), change});
	ASSERT_TRUE(VertexUnit().graphAuthored);
	const auto parameter = std::ranges::find_if(VertexUnit().graph->nodes, [](const auto& node) {
		return node->data.kind == ShaderNodeKind::Input &&
			std::ranges::any_of(node->outputs, [](const auto& socket) {
				return socket->data.semantic == "pc.scale";
			});
	});
	ASSERT_NE(parameter, VertexUnit().graph->nodes.end());
	const auto sourceId = (*parameter)->data.id;
	const auto field = std::ranges::find_if((*parameter)->outputs, [](const auto& socket) {
		return socket->data.semantic == "pc.scale";
	});
	ASSERT_NE(field, (*parameter)->outputs.end());
	const auto fieldId = (*field)->data.id;
	m_eventBus.Emit(editor::event::ShaderFieldRemoveRequested{
		ShaderUid(), kStage, ShaderSection::UniformBuffers, 0, -1});
	ASSERT_TRUE(VertexUnit().graphError.empty()) << VertexUnit().graphError;
	ASSERT_TRUE(VertexUnit().graph->Find(sourceId));
	EXPECT_TRUE(std::ranges::any_of(VertexUnit().graph->Find(sourceId)->outputs, [&](const auto& socket) {
		return socket->data.id == fieldId && socket->data.semantic == "pc.scale";
	}));
	m_eventBus.Emit(editor::event::ShaderFieldSetRequested{
		ShaderUid(), kStage, ShaderSection::PushConstants, 0, -1, "name", std::string("strength")});
	ASSERT_TRUE(VertexUnit().graphError.empty()) << VertexUnit().graphError;
	const auto* renamed = VertexUnit().graph->Find(sourceId);
	ASSERT_TRUE(renamed);
	const auto socket = std::ranges::find_if(renamed->outputs, [&](const auto& output) { return output->data.id == fieldId; });
	ASSERT_NE(socket, renamed->outputs.end());
	EXPECT_EQ((*socket)->data.semantic, "pc.strength");
	EXPECT_NE(VertexUnit().code.find("pc.strength"), std::string::npos);
	m_operations.Undo();
	ASSERT_TRUE(VertexUnit().graphError.empty()) << VertexUnit().graphError;
	EXPECT_NE(VertexUnit().code.find("pc.scale"), std::string::npos);
}

TEST_F(ShaderControllerTest, StructureAddedBindingBecomesAnAuthoredGraphSource)
{
	m_eventBus.Emit(editor::event::ShaderCodeSetRequested{ShaderUid(), kStage,
		"#version 450\nvoid main(){gl_Position=vec4(2.0*3.0);}"});
	CreateVertexGraph();
	ASSERT_TRUE(VertexUnit().graph);
	const auto constant = std::ranges::find_if(VertexUnit().graph->nodes, [](const auto& node) {
		return node->data.kind == ShaderNodeKind::Math && std::ranges::any_of(node->inputs,
			[](const auto& input) { return !input->data.defaultValue.empty(); });
	});
	ASSERT_NE(constant, VertexUnit().graph->nodes.end());
	const auto input = std::ranges::find_if((*constant)->inputs,
		[](const auto& socket) { return !socket->data.defaultValue.empty(); });
	ASSERT_NE(input, (*constant)->inputs.end());
	ShaderGraphEdit change;
	change.kind = ShaderGraphEditKind::SetDefault; change.function = (*constant)->data.function;
	change.node = (*constant)->data.id; change.input = (*input)->data.id; change.value = "4.0";
	m_eventBus.Emit(editor::event::ShaderGraphEditRequested{ShaderUid(), kStage, VertexUnit().GetVersion(), change});
	ASSERT_TRUE(VertexUnit().graphAuthored);
	const S_StructDef block{0, "ExtraParameters", {{0, "gain", ParaType::FLOAT, ""}}, "extra"};
	m_eventBus.Emit(editor::event::ShaderElementSetRequested{
		ShaderUid(), kStage, ShaderSection::UniformBuffers, -1, 0, block, true});
	ASSERT_TRUE(VertexUnit().graphError.empty()) << VertexUnit().graphError;
	const auto addedGraph = VertexUnit().graph->Serialize();
	m_operations.Undo();
	EXPECT_TRUE(VertexUnit().parsed.ubuffer_list.empty());
	m_operations.Redo();
	EXPECT_EQ(VertexUnit().graph->Serialize(), addedGraph);
	m_eventBus.Emit(editor::event::ShaderFieldRemoveRequested{
		ShaderUid(), kStage, ShaderSection::UniformBuffers, 0, -1});
	ASSERT_TRUE(VertexUnit().graphError.empty()) << VertexUnit().graphError;
	m_operations.Undo();
	EXPECT_EQ(VertexUnit().graph->Serialize(), addedGraph);
	const auto source = std::ranges::find_if(VertexUnit().graph->nodes, [](const auto& node) {
		return node->data.kind == ShaderNodeKind::Input &&
			std::ranges::any_of(node->outputs, [](const auto& socket) {
				return socket->data.semantic == "extra.gain";
			});
	});
	ASSERT_NE(source, VertexUnit().graph->nodes.end());
	const auto field = std::ranges::find_if((*source)->outputs, [](const auto& socket) {
		return socket->data.semantic == "extra.gain";
	});
	ASSERT_NE(field, (*source)->outputs.end());
	EXPECT_EQ((*field)->data.type, "float");
	const auto math = std::ranges::find_if(VertexUnit().graph->nodes, [](const auto& node) {
		return node->data.kind == ShaderNodeKind::Math;
	});
	ASSERT_NE(math, VertexUnit().graph->nodes.end());
	ShaderGraphEdit connect;
	connect.kind = ShaderGraphEditKind::Connect; connect.function = (*math)->data.function;
	connect.node = (*math)->data.id; connect.input = (*math)->inputs.front()->data.id;
	connect.sourceNode = (*source)->data.id; connect.output = (*field)->data.id;
	m_eventBus.Emit(editor::event::ShaderGraphEditRequested{ShaderUid(), kStage, VertexUnit().GetVersion(), connect});
	ASSERT_TRUE(VertexUnit().graphError.empty()) << VertexUnit().graphError;
	EXPECT_EQ(VertexUnit().code.find("extra.gain"), std::string::npos);
	EXPECT_TRUE(VertexUnit().compileDirty);
	EXPECT_TRUE(VertexUnit().graphAuthored);
}

TEST_F(ShaderControllerTest, LegacyFieldUndoRetainsLosslessAstAfterRejectedGeneration)
{
	const std::string code = "#version 450\nlayout(location=0) in vec3 position; void main() { for (int i=0; i<2; ++i) { gl_Position = vec4(position, 1.0); } }";
	VertexUnit().code = code;
	VertexUnit().parsed = ShaderParser::ParseShaderStructure(code);
	CreateVertexGraph();
	ASSERT_TRUE(VertexUnit().parsed.ast.error.empty()) << VertexUnit().parsed.ast.error;
	VertexUnit().parsed.AB_list.front().typeName.clear();
	m_eventBus.Emit(editor::event::ShaderFieldSetRequested{
		ShaderUid(), kStage, ShaderSection::Attributes, 0, -1, "name", "invalid name"});
	EXPECT_FALSE(VertexUnit().parsed.ast.error.empty());
	EXPECT_EQ(VertexUnit().code, code);
	EXPECT_FALSE(VertexUnit().parsed.ast.tree.empty());
	m_operations.Undo();
	EXPECT_TRUE(VertexUnit().parsed.ast.error.empty()) << VertexUnit().parsed.ast.error;
	EXPECT_EQ(VertexUnit().parsed.AB_list.front().name, "position");
	EXPECT_TRUE(VertexUnit().parsed.AB_list.front().typeName.empty());
	EXPECT_NE(VertexUnit().code.find("for"), std::string::npos);
	EXPECT_TRUE(VertexUnit().parsed.ast.graph);
}

TEST_F(ShaderControllerTest, ScriptEditFinishesPendingCodeGestureBeforeRecordingItsChange)
{
	m_eventBus.Emit(editor::event::ShaderEditBeginRequested{ShaderUid(), kStage});
	m_eventBus.Emit(editor::event::ShaderCodeSetRequested{ShaderUid(), kStage, "typed draft"});
	m_eventBus.Emit(editor::intent::SetShaderUnitCode{ShaderUid(), kVertex, "script draft"});
	m_eventBus.Emit(editor::event::ShaderEditEndRequested{ShaderUid(), kStage});
	m_operations.Undo();
	EXPECT_EQ(VertexUnit().code, "typed draft");
	m_operations.Undo();
	EXPECT_EQ(VertexUnit().code, "VERT_V0");
	EXPECT_FALSE(m_operations.CanUndo());
	m_operations.Redo();
	m_operations.Redo();
	EXPECT_EQ(VertexUnit().code, "script draft");
}

// --- Neural compile manifest extraction and publication --------------------

TEST(NeuralShaderGraph, CompileNeuralShaderExtractsManifestAndReconcilesSockets)
{
	Editor editor(nullptr);
	editor.Initialize();
	editor.NewScene();
	auto& events = editor.GetEventQueue();
	events.Emit(editor::intent::CreateRenderGraph{});
	const auto neural = AddNeuralNode(editor, "neural");
	ASSERT_TRUE(neural.shader);
	ConnectGraph(editor, "compose", "outputComposed", "neural", "image");
	ConnectGraph(editor, "neural", "outputImage", "", "color");

	std::string extractedSource;
	editor.SetNeuralManifestExtractor([&](const std::string_view source) {
		extractedSource = std::string(source);
		return ParseNeuralManifest(kExpandedNeuralManifest);
	});
	const std::string source = "class NeuralPass:\n    pass # two inputs and two outputs\n";
	events.Emit(editor::intent::SetNeuralShaderCode{neural.shaderUid, source});
	std::string error;
	events.Emit(editor::intent::CompileNeuralShader{neural.shaderUid, &error});
	ASSERT_TRUE(error.empty()) << error;
	EXPECT_EQ(extractedSource, source);
	EXPECT_EQ(neural.shader->GetCode(), source);
	EXPECT_EQ(neural.shader->GetCompiledCode(), source);
	EXPECT_TRUE(neural.shader->HasCompiledProgram());
	EXPECT_EQ(neural.shader->GetManifest(), ParseNeuralManifest(kExpandedNeuralManifest));
	EXPECT_FALSE(neural.shader->IsCompileDirty());
	EXPECT_TRUE(neural.shader->GetErrorMessage().empty());

	const auto& graph = editor.GetRenderGraph();
	const auto* node = graph.FindNode(neural.name);
	ASSERT_NE(node, nullptr);
	ASSERT_NE(node->FindInput("image"), nullptr);
	ASSERT_NE(node->FindInput("mask"), nullptr);
	ASSERT_NE(node->FindOutput("outputImage"), nullptr);
	ASSERT_NE(node->FindOutput("extraOut"), nullptr);
	ASSERT_TRUE(node->FindInput("image")->IsConnected());
	EXPECT_EQ(node->FindInput("image")->incoming.from->owner->name, "compose");
	EXPECT_EQ(graph.sceneOutputs.at("color").node, neural.name);
	EXPECT_EQ(graph.sceneOutputs.at("color").port, "outputImage");

	const auto definition = editor.GetResourceManager().Get<RenderGraphNodeData>(graph.NodeUid(*node));
	ASSERT_TRUE(definition);
	EXPECT_TRUE(std::ranges::any_of(definition->inputs, [](const CPUPort& port) { return port.name == "mask"; }));
	EXPECT_TRUE(std::ranges::any_of(definition->outputs, [](const CPUPort& port) { return port.name == "extraOut"; }));
}

TEST(NeuralShaderGraph, NeuralCompileFailureRollsBack)
{
	Editor editor(nullptr);
	editor.Initialize();
	editor.NewScene();
	auto& events = editor.GetEventQueue();
	events.Emit(editor::intent::CreateRenderGraph{});
	const auto neural = AddNeuralNode(editor, "neural");
	ASSERT_TRUE(neural.shader);
	ConnectGraph(editor, "compose", "outputComposed", "neural", "image");
	ConnectGraph(editor, "neural", "outputImage", "", "color");

	const std::string originalCompiled = neural.shader->GetCompiledCode();
	const auto originalManifest = neural.shader->GetManifest();
	const std::string draft = "class NeuralPass:\n    pass # failing draft\n";
	events.Emit(editor::intent::SetNeuralShaderCode{neural.shaderUid, draft});
	const auto recordBeforeCompile = project::ToRecord(editor.GetRenderGraph());
	const auto historyBeforeCompile = editor.GetHistory().undo.size();

	editor.SetNeuralManifestExtractor([](std::string_view) -> NeuralManifest {
		throw std::runtime_error("describe failed: bad pass source");
	});
	std::string error;
	events.Emit(editor::intent::CompileNeuralShader{neural.shaderUid, &error});
	ASSERT_NE(error.find("describe failed: bad pass source"), std::string::npos) << error;
	EXPECT_EQ(error, neural.shader->GetErrorMessage());
	EXPECT_EQ(error, neural.shader->GetStage(ShaderType::NEURAL).compileError);
	EXPECT_EQ(neural.shader->GetCode(), draft);
	EXPECT_EQ(neural.shader->GetCompiledCode(), originalCompiled);
	EXPECT_EQ(neural.shader->GetManifest(), originalManifest);
	EXPECT_TRUE(neural.shader->IsCompileDirty());
	EXPECT_EQ(project::ToRecord(editor.GetRenderGraph()), recordBeforeCompile);
	EXPECT_EQ(editor.GetHistory().undo.size(), historyBeforeCompile);
	const auto* node = editor.GetRenderGraph().FindNode(neural.name);
	ASSERT_NE(node, nullptr);
	EXPECT_EQ(node->inputs.size(), 1u);
	EXPECT_EQ(node->inputs[0]->name, "image");
	EXPECT_EQ(node->outputs.size(), 1u);
	EXPECT_EQ(node->outputs[0]->name, "outputImage");
	ASSERT_TRUE(node->FindInput("image")->IsConnected());
	EXPECT_EQ(node->FindInput("image")->incoming.from->owner->name, "compose");
	EXPECT_EQ(editor.GetRenderGraph().sceneOutputs.at("color").node, neural.name);
	EXPECT_EQ(editor.GetRenderGraph().sceneOutputs.at("color").port, "outputImage");

	// A malformed typed manifest is rejected before mutating program or sockets.
	editor.SetNeuralManifestExtractor([](std::string_view) { return NeuralManifest{}; });
	std::string invalidError;
	events.Emit(editor::intent::CompileNeuralShader{neural.shaderUid, &invalidError});
	EXPECT_FALSE(invalidError.empty());
	EXPECT_EQ(neural.shader->GetErrorMessage(), invalidError);
	EXPECT_EQ(neural.shader->GetCompiledCode(), originalCompiled);
	EXPECT_EQ(neural.shader->GetManifest(), originalManifest);
	EXPECT_EQ(project::ToRecord(editor.GetRenderGraph()), recordBeforeCompile);
	EXPECT_EQ(editor.GetHistory().undo.size(), historyBeforeCompile);
}

TEST(NeuralShaderGraph, NeuralUndoRedoRestoresProgramAndPorts)
{
	Editor editor(nullptr);
	editor.Initialize();
	editor.NewScene();
	auto& events = editor.GetEventQueue();
	events.Emit(editor::intent::CreateRenderGraph{});
	const auto neural = AddNeuralNode(editor, "neural");
	ASSERT_TRUE(neural.shader);
	ConnectGraph(editor, "compose", "outputComposed", "neural", "image");
	ConnectGraph(editor, "neural", "outputImage", "", "color");
	const int graphUid = editor.GetRenderGraph().GetObjectID();
	events.Emit(editor::event::GraphAliasSetRequested{
		graphUid, {"neural", PortDirection::Output, "outputImage"}, "Result"});
	ASSERT_EQ(editor.GetRenderGraph().FindNode("neural")->data.outputAliases.at("outputImage"), "Result");
	const auto recordBefore = project::ToRecord(editor.GetRenderGraph());
	const std::string originalSource = neural.shader->GetCompiledCode();
	const auto originalManifest = neural.shader->GetManifest();

	const std::string newSource = "class NeuralPass:\n    pass # renamed output\n";
	editor.SetNeuralManifestExtractor([](std::string_view) {
		return ParseNeuralManifest(kRenamedOutputManifest);
	});
	events.Emit(editor::intent::SetNeuralShaderCode{neural.shaderUid, newSource});
	std::string error;
	events.Emit(editor::intent::CompileNeuralShader{neural.shaderUid, &error});
	ASSERT_TRUE(error.empty()) << error;
	EXPECT_EQ(neural.shader->GetCompiledCode(), newSource);
	EXPECT_EQ(neural.shader->GetManifest(), ParseNeuralManifest(kRenamedOutputManifest));
	const auto* compiled = editor.GetRenderGraph().FindNode(neural.name);
	ASSERT_NE(compiled, nullptr);
	ASSERT_NE(compiled->FindOutput("nextOut"), nullptr);
	ASSERT_NE(compiled->FindOutput("outputImage"), nullptr);
	EXPECT_EQ(compiled->data.outputAliases.at("outputImage"), "Result");
	EXPECT_EQ(editor.GetRenderGraph().sceneOutputs.at("color").port, "outputImage");

	ConnectGraph(editor, "neural", "nextOut", "", "color");
	EXPECT_EQ(editor.GetRenderGraph().sceneOutputs.at("color").port, "nextOut");
	ASSERT_NE(editor.GetRenderGraph().FindNode(neural.name)->FindOutput("outputImage"), nullptr);
	ASSERT_NE(editor.GetRenderGraph().FindNode(neural.name)->FindOutput("nextOut"), nullptr);

	editor.GetOperations().Undo();
	EXPECT_EQ(editor.GetRenderGraph().sceneOutputs.at("color").port, "outputImage");
	ASSERT_NE(editor.GetRenderGraph().FindNode(neural.name)->FindOutput("outputImage"), nullptr);

	editor.GetOperations().Undo();
	EXPECT_EQ(neural.shader->GetCompiledCode(), originalSource);
	EXPECT_EQ(neural.shader->GetManifest(), originalManifest);
	EXPECT_EQ(editor.GetRenderGraph().FindNode(neural.name)->FindOutput("nextOut"), nullptr);
	ASSERT_NE(editor.GetRenderGraph().FindNode(neural.name)->FindOutput("outputImage"), nullptr);
	EXPECT_EQ(editor.GetRenderGraph().sceneOutputs.at("color").node, neural.name);
	EXPECT_EQ(editor.GetRenderGraph().sceneOutputs.at("color").port, "outputImage");
	EXPECT_EQ(editor.GetRenderGraph().FindNode(neural.name)->data.outputAliases.at("outputImage"), "Result");
	ASSERT_TRUE(editor.GetRenderGraph().FindNode(neural.name)->FindInput("image")->IsConnected());
	EXPECT_EQ(project::ToRecord(editor.GetRenderGraph()), recordBefore);

	editor.GetOperations().Redo();
	EXPECT_EQ(neural.shader->GetCompiledCode(), newSource);
	EXPECT_EQ(neural.shader->GetManifest(), ParseNeuralManifest(kRenamedOutputManifest));
	ASSERT_NE(editor.GetRenderGraph().FindNode(neural.name)->FindOutput("nextOut"), nullptr);
	ASSERT_NE(editor.GetRenderGraph().FindNode(neural.name)->FindOutput("outputImage"), nullptr);

	editor.GetOperations().Redo();
	EXPECT_EQ(editor.GetRenderGraph().sceneOutputs.at("color").port, "nextOut");
	ASSERT_NE(editor.GetRenderGraph().FindNode(neural.name)->FindOutput("nextOut"), nullptr);
	ASSERT_NE(editor.GetRenderGraph().FindNode(neural.name)->FindOutput("outputImage"), nullptr);
	ASSERT_TRUE(editor.GetRenderGraph().FindNode(neural.name)->FindInput("image")->IsConnected());
}

TEST(NeuralShaderGraph, NeuralCompileRetainsConnectedObsoleteOutputThroughUndoRedo)
{
	Editor editor(nullptr);
	editor.Initialize();
	editor.NewScene();
	auto& events = editor.GetEventQueue();
	events.Emit(editor::intent::CreateRenderGraph{});
	const auto neural = AddNeuralNode(editor, "neural");
	ASSERT_TRUE(neural.shader);
	ConnectGraph(editor, "compose", "outputComposed", "neural", "image");
	ConnectGraph(editor, "neural", "outputImage", "", "color");
	const std::string originalSource = neural.shader->GetCompiledCode();
	const auto originalManifest = neural.shader->GetManifest();

	editor.SetNeuralManifestExtractor([](std::string_view) {
		return ParseNeuralManifest(kReplacedOutputManifest);
	});
	const std::string newSource = "class NeuralPass:\n    pass # replaced output\n";
	events.Emit(editor::intent::SetNeuralShaderCode{neural.shaderUid, newSource});
	std::string error;
	events.Emit(editor::intent::CompileNeuralShader{neural.shaderUid, &error});
	ASSERT_TRUE(error.empty()) << error;
	EXPECT_EQ(neural.shader->GetCompiledCode(), newSource);
	EXPECT_EQ(neural.shader->GetManifest(), ParseNeuralManifest(kReplacedOutputManifest));
	const auto* compiled = editor.GetRenderGraph().FindNode(neural.name);
	ASSERT_NE(compiled, nullptr);
	ASSERT_NE(compiled->FindOutput("outputImage"), nullptr);
	ASSERT_NE(compiled->FindOutput("nextOut"), nullptr);
	EXPECT_EQ(editor.GetRenderGraph().sceneOutputs.at("color").port, "outputImage");
	EXPECT_TRUE(HasGraphDiagnostic(
		ValidateCPUGraph(editor.GetRenderGraph(), editor.GetRenderManager().Defaults()),
		"neural", "outputImage", "no longer declared"));

	editor.GetOperations().Undo();
	EXPECT_EQ(neural.shader->GetCompiledCode(), originalSource);
	EXPECT_EQ(neural.shader->GetManifest(), originalManifest);
	EXPECT_EQ(editor.GetRenderGraph().FindNode(neural.name)->FindOutput("nextOut"), nullptr);
	ASSERT_NE(editor.GetRenderGraph().FindNode(neural.name)->FindOutput("outputImage"), nullptr);
	EXPECT_EQ(editor.GetRenderGraph().sceneOutputs.at("color").node, neural.name);
	EXPECT_EQ(editor.GetRenderGraph().sceneOutputs.at("color").port, "outputImage");
	EXPECT_TRUE(ValidateCPUGraph(editor.GetRenderGraph(), editor.GetRenderManager().Defaults()).empty());

	editor.GetOperations().Redo();
	EXPECT_EQ(neural.shader->GetCompiledCode(), newSource);
	EXPECT_EQ(neural.shader->GetManifest(), ParseNeuralManifest(kReplacedOutputManifest));
	ASSERT_NE(editor.GetRenderGraph().FindNode(neural.name)->FindOutput("outputImage"), nullptr);
	ASSERT_NE(editor.GetRenderGraph().FindNode(neural.name)->FindOutput("nextOut"), nullptr);
	EXPECT_EQ(editor.GetRenderGraph().sceneOutputs.at("color").port, "outputImage");
	EXPECT_TRUE(HasGraphDiagnostic(
		ValidateCPUGraph(editor.GetRenderGraph(), editor.GetRenderManager().Defaults()),
		"neural", "outputImage", "no longer declared"));
}

TEST(NeuralShaderGraph, NeuralCompileKeepsConnectedObsoleteSocketsAsDiagnostics)
{
	RecordingSink sink;
	Editor editor(&sink);
	editor.Initialize();
	editor.NewScene();
	auto& events = editor.GetEventQueue();
	events.Emit(editor::intent::CreateRenderGraph{});
	const auto neural = AddNeuralNode(editor, "neural");
	ASSERT_TRUE(neural.shader);
	ConnectGraph(editor, "compose", "outputComposed", "neural", "image");
	ConnectGraph(editor, "neural", "outputImage", "", "color");
	sink.posted.clear();

	editor.SetNeuralManifestExtractor([](std::string_view) {
		return ParseNeuralManifest(kMaskedInputManifest);
	});
	events.Emit(editor::intent::SetNeuralShaderCode{neural.shaderUid, "masked source"});
	std::string error;
	events.Emit(editor::intent::CompileNeuralShader{neural.shaderUid, &error});
	ASSERT_TRUE(error.empty()) << error;
	ASSERT_NE(editor.GetRenderGraph().FindNode(neural.name)->FindInput("mask"), nullptr);
	EXPECT_EQ(sink.Count<render::UploadShaderRequest>(), 0);
	EXPECT_EQ(sink.Count<render::CompileRenderGraphRequest>(), 0);
	ConnectGraph(editor, "compose", "outputComposed", "neural", "mask");
	ASSERT_TRUE(ValidateCPUGraph(editor.GetRenderGraph(), editor.GetRenderManager().Defaults()).empty());
	ASSERT_NE(sink.LastGraphRequest(), nullptr);
	sink.posted.clear();

	editor.SetNeuralManifestExtractor([](std::string_view) {
		return ParseNeuralManifest(kSingleInputManifest);
	});
	events.Emit(editor::intent::SetNeuralShaderCode{neural.shaderUid, "single source"});
	events.Emit(editor::intent::CompileNeuralShader{neural.shaderUid, &error});
	ASSERT_TRUE(error.empty()) << error;
	EXPECT_EQ(neural.shader->GetCompiledCode(), "single source");
	EXPECT_EQ(neural.shader->GetManifest(), ParseNeuralManifest(kSingleInputManifest));
	const auto* obsolete = editor.GetRenderGraph().FindNode(neural.name);
	ASSERT_NE(obsolete, nullptr);
	ASSERT_NE(obsolete->FindInput("mask"), nullptr);
	EXPECT_TRUE(obsolete->FindInput("mask")->IsConnected());
	const auto diagnostics = ValidateCPUGraph(editor.GetRenderGraph(), editor.GetRenderManager().Defaults());
	EXPECT_TRUE(HasGraphDiagnostic(diagnostics, "neural", "mask", "no longer declared"));
	EXPECT_FALSE(editor.GetRenderManager().Problems().empty());
	EXPECT_EQ(sink.Count<render::UploadShaderRequest>(), 0);
	EXPECT_EQ(sink.Count<render::CompileRenderGraphRequest>(), 0);

	DisconnectGraph(editor, "neural", "mask");
	EXPECT_EQ(editor.GetRenderGraph().FindNode(neural.name)->FindInput("mask"), nullptr);
	EXPECT_TRUE(ValidateCPUGraph(editor.GetRenderGraph(), editor.GetRenderManager().Defaults()).empty());
	EXPECT_TRUE(editor.GetRenderManager().Problems().empty());
	ASSERT_NE(sink.LastGraphRequest(), nullptr);
	EXPECT_EQ(sink.Count<render::UploadShaderRequest>(), 1);
	EXPECT_EQ(sink.Count<render::CompileRenderGraphRequest>(), 1);
}

TEST(NeuralShaderGraph, NeuralCompileEmitsShaderCompiledAndPublishesOnce)
{
	RecordingSink sink;
	Editor editor(&sink);
	editor.Initialize();
	editor.NewScene();
	auto& events = editor.GetEventQueue();
	events.Emit(editor::intent::CreateRenderGraph{});
	const auto neural = AddNeuralNode(editor, "neural");
	ASSERT_TRUE(neural.shader);
	ConnectGraph(editor, "compose", "outputComposed", "neural", "image");
	ConnectGraph(editor, "neural", "outputImage", "", "color");

	int compiled = 0;
	bool uploaded = false;
	events.Subscribe<editor::event::ShaderCompiled>([&](const editor::event::ShaderCompiled& e) {
		if (e.shaderObjectId != neural.shaderUid) return;
		++compiled;
		uploaded = e.uploaded;
	});
	editor.SetNeuralManifestExtractor([](std::string_view) { return IdentityNeuralManifest(); });
	events.Emit(editor::intent::SetNeuralShaderCode{neural.shaderUid, "compiled source"});
	const auto history = editor.GetHistory().undo.size();
	sink.posted.clear();
	std::string error;
	events.Emit(editor::intent::CompileNeuralShader{neural.shaderUid, &error});
	ASSERT_TRUE(error.empty()) << error;
	EXPECT_EQ(compiled, 1);
	EXPECT_TRUE(uploaded);
	EXPECT_EQ(editor.GetHistory().undo.size(), history + 1);
	EXPECT_EQ(sink.Count<render::UploadShaderRequest>(), 1);
	EXPECT_EQ(sink.Count<render::CompileRenderGraphRequest>(), 1);
	const auto* request = sink.LastGraphRequest();
	ASSERT_NE(request, nullptr);
	ASSERT_TRUE(request->graph);
	ASSERT_TRUE(request->shaders.contains("neural"));
	EXPECT_EQ(request->shaders.at("neural").uid, neural.shaderUid);
	EXPECT_EQ(request->shaders.at("neural").version, neural.shader->GetVersion());
	const auto* published = request->graph->FindNode("neural");
	ASSERT_NE(published, nullptr);
	EXPECT_EQ(published->FindOutput("outputImage")->data.tag->format, GraphFormat::Rgba16f);

	// Recompiling an identical program neither records history nor republishes.
	events.Emit(editor::intent::CompileNeuralShader{neural.shaderUid, &error});
	ASSERT_TRUE(error.empty()) << error;
	EXPECT_EQ(compiled, 1);
	EXPECT_EQ(editor.GetHistory().undo.size(), history + 1);
	EXPECT_EQ(sink.Count<render::UploadShaderRequest>(), 1);
	EXPECT_EQ(sink.Count<render::CompileRenderGraphRequest>(), 1);
}

TEST(NeuralShaderGraph, InteractiveNeuralInputEditsAreRejectedWithoutCompileDraft)
{
	RecordingSink sink;
	Editor editor(&sink);
	editor.Initialize();
	editor.NewScene();
	auto& events = editor.GetEventQueue();
	events.Emit(editor::intent::CreateRenderGraph{});
	const auto neural = AddNeuralNode(editor, "neural");
	ASSERT_TRUE(neural.shader);
	ConnectGraph(editor, "compose", "outputComposed", "neural", "image");
	ConnectGraph(editor, "neural", "outputImage", "", "color");
	sink.posted.clear();
	const auto recordBefore = project::ToRecord(editor.GetRenderGraph());
	const auto history = editor.GetHistory().undo.size();

	std::string error;
	events.Emit(editor::intent::DisconnectRenderGraph{{"neural", "image"}, &error});
	EXPECT_FALSE(error.empty());
	EXPECT_NE(error.find("not connected"), std::string::npos) << error;
	const auto* node = editor.GetRenderGraph().FindNode(neural.name);
	ASSERT_NE(node, nullptr);
	ASSERT_NE(node->FindInput("image"), nullptr);
	ASSERT_TRUE(node->FindInput("image")->IsConnected());
	EXPECT_EQ(node->FindInput("image")->incoming.from->owner->name, "compose");
	EXPECT_EQ(project::ToRecord(editor.GetRenderGraph()), recordBefore);
	EXPECT_EQ(editor.GetHistory().undo.size(), history);

	error.clear();
	events.Emit(editor::intent::ConnectRenderGraph{
		{"geometry", "gObjectID"}, {"neural", "image"}, &error});
	EXPECT_FALSE(error.empty());
	EXPECT_NE(error.find("neural input requires"), std::string::npos) << error;
	node = editor.GetRenderGraph().FindNode(neural.name);
	ASSERT_NE(node->FindInput("image"), nullptr);
	ASSERT_TRUE(node->FindInput("image")->IsConnected());
	EXPECT_EQ(node->FindInput("image")->incoming.from->owner->name, "compose");
	EXPECT_EQ(project::ToRecord(editor.GetRenderGraph()), recordBefore);
	EXPECT_EQ(editor.GetHistory().undo.size(), history);

	error.clear();
	events.Emit(editor::intent::DisconnectRenderGraph{{"", "color"}, &error});
	EXPECT_FALSE(error.empty());
	EXPECT_NE(error.find("scene color output is not connected"), std::string::npos) << error;
	EXPECT_NE(editor.GetRenderGraph().sceneOutputs.find("color"), editor.GetRenderGraph().sceneOutputs.end());
	EXPECT_EQ(project::ToRecord(editor.GetRenderGraph()), recordBefore);
	EXPECT_EQ(editor.GetHistory().undo.size(), history);
	EXPECT_EQ(sink.Count<render::UploadShaderRequest>(), 0);
	EXPECT_EQ(sink.Count<render::CompileRenderGraphRequest>(), 0);
}

TEST(NeuralShaderGraph, NeuralCompileRejectsUnrelatedNeuralDraftDiagnostics)
{
	RecordingSink sink;
	Editor editor(&sink);
	editor.Initialize();
	editor.NewScene();
	auto& events = editor.GetEventQueue();
	events.Emit(editor::intent::CreateRenderGraph{});
	const auto target = AddNeuralNode(editor, "target");
	const auto other = AddNeuralNode(editor, "other");
	ASSERT_TRUE(target.shader);
	ASSERT_TRUE(other.shader);
	ConnectGraph(editor, "compose", "outputComposed", "other", "image");
	ConnectGraph(editor, "other", "outputImage", "", "color");

	editor.SetNeuralManifestExtractor([](std::string_view) {
		return ParseNeuralManifest(kMaskedInputManifest);
	});
	std::string error;
	events.Emit(editor::intent::SetNeuralShaderCode{other.shaderUid, "other masked source"});
	events.Emit(editor::intent::CompileNeuralShader{other.shaderUid, &error});
	ASSERT_TRUE(error.empty()) << error;
	ASSERT_NE(editor.GetRenderGraph().FindNode("other")->FindInput("mask"), nullptr);
	ASSERT_TRUE(HasGraphDiagnostic(
		ValidateCPUGraph(editor.GetRenderGraph(), editor.GetRenderManager().Defaults()),
		"other", "mask", "not connected"));
	sink.posted.clear();

	editor.SetNeuralManifestExtractor([](std::string_view) {
		return ParseNeuralManifest(kSingleInputManifest);
	});
	const std::string targetCompiledBefore = target.shader->GetCompiledCode();
	events.Emit(editor::intent::SetNeuralShaderCode{target.shaderUid, "target new source"});
	error.clear();
	events.Emit(editor::intent::CompileNeuralShader{target.shaderUid, &error});
	EXPECT_FALSE(error.empty());
	EXPECT_NE(error.find("other"), std::string::npos) << error;
	EXPECT_NE(error.find("not connected"), std::string::npos) << error;
	EXPECT_EQ(target.shader->GetCompiledCode(), targetCompiledBefore);
	EXPECT_EQ(target.shader->GetCode(), "target new source");
	EXPECT_TRUE(target.shader->IsCompileDirty());
	ASSERT_NE(editor.GetRenderGraph().FindNode("other")->FindInput("mask"), nullptr);
	EXPECT_TRUE(HasGraphDiagnostic(
		ValidateCPUGraph(editor.GetRenderGraph(), editor.GetRenderManager().Defaults()),
		"other", "mask", "not connected"));
	EXPECT_EQ(sink.Count<render::UploadShaderRequest>(), 0);
	EXPECT_EQ(sink.Count<render::CompileRenderGraphRequest>(), 0);
}

TEST(NeuralCompileOperation, SerializesProgramManifest)
{
	const auto manifest = ParseNeuralManifest(kExpandedNeuralManifest);
	const NeuralProgram before{"old source", IdentityNeuralManifest()};
	const NeuralProgram after{"new source", manifest};
	std::unique_ptr<Operation> op = std::make_unique<SetNeuralCompiledProgramOp>(7, before, after);
	auto restored = RoundTrip(op);
	ASSERT_NE(restored, nullptr);
	EXPECT_EQ(restored->Label(), "Compile Neural Shader");
	EventQueue events;
	std::vector<editor::event::NeuralCompiledProgramSetRequested> applied;
	events.Subscribe<editor::event::NeuralCompiledProgramSetRequested>(
		[&](const auto& e) { applied.push_back(e); });
	auto ctx = OperationTestAccess::Context(events);
	restored->Apply(ctx);
	ASSERT_EQ(applied.size(), 1u);
	EXPECT_EQ(applied[0].shaderUid, 7);
	EXPECT_EQ(applied[0].code, "new source");
	EXPECT_EQ(applied[0].manifest, manifest);
	restored->Inverse()->Apply(ctx);
	ASSERT_EQ(applied.size(), 2u);
	EXPECT_EQ(applied[1].code, "old source");
	EXPECT_EQ(applied[1].manifest, IdentityNeuralManifest());
}
