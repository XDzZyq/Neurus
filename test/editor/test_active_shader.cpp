#include <gtest/gtest.h>
#include <cereal/archives/json.hpp>
#include <nlohmann/json.hpp>
#include <sstream>

#include "editor/components/HistoryComponent.hpp"

#include "asset/ResourceManager.hpp"
#include "asset/data/RenderGraphData.hpp"
#include "asset/data/ShaderData.hpp"
#include "asset/data/render_graph/CPUGraphValidation.hpp"
#include "editor/Editor.hpp"
#include "editor/RenderManager.hpp"
#include "editor/events/GraphEvents.hpp"
#include "editor/events/SceneEvents.hpp"
#include "editor/events/ShaderEvents.hpp"
#include "editor/operations/PassShaderStageOperation.hpp"
#include "render_api/RenderRequestSink.hpp"
#include "render_api/RenderRequests.hpp"
#include "scene/Mesh.hpp"
#include "scene/Scene.hpp"
#include "shader/ShaderAstBackend.hpp"

#include <algorithm>
#include <variant>

namespace {

class ShaderSink : public neurus::render::RenderRequestSink
{
public:
	void Post(neurus::render::RenderRequest&& request) override { requests.push_back(std::move(request)); }
	std::vector<neurus::render::RenderRequest> requests;
};

void RemoveHistoryArtifacts(nlohmann::json& value, bool before, bool after)
{
	if (value.is_object())
	{
		if (before) value.erase("beforeSpv");
		if (after) value.erase("afterSpv");
	}
	if (value.is_structured())
		for (auto& child : value)
			RemoveHistoryArtifacts(child, before, after);
}

class ActiveShaderTest : public ::testing::Test
{
protected:
	void SetUp() override
	{
		editor.Initialize();
		editor.NewScene();
		editor.GetEventQueue().Emit(neurus::editor::intent::CreateRenderGraph{});
		Select("compose");
	}
	void Select(const std::string& name)
	{
		const auto view = editor.GetRenderGraphView();
		editor.OnUIEvent(neurus::editor::intent::SelectGraphDocumentNode{
			{view.projectEpoch, view.graph->GetObjectID(), view.revision}, name});
		editor.Edit();
	}
	neurus::ShaderEditorView Create()
	{
		editor.OnUIEvent(neurus::editor::intent::CreateEditorShader{editor.GetActiveShaderView().target});
		editor.Edit();
		return editor.GetActiveShaderView();
	}
	void Code(const neurus::ShaderEditorTarget& target, neurus::ShaderType stage, const std::string& code)
	{
		editor.OnUIEvent(neurus::editor::intent::BeginEditorShaderEdit{target, stage});
		editor.OnUIEvent(neurus::editor::intent::SetEditorShaderCode{target, stage, code});
		editor.OnUIEvent(neurus::editor::intent::EndEditorShaderEdit{target, stage});
		editor.Edit();
	}
	ShaderSink sink;
	neurus::Editor editor{&sink};
};

TEST_F(ActiveShaderTest, DefaultPreviewAndCreationTrackGraphAndMeshOwners)
{
	auto view = editor.GetActiveShaderView();
	EXPECT_EQ(view.target.node, "compose");
	EXPECT_EQ(view.label, "Composition");
	EXPECT_TRUE(view.readOnly);
	EXPECT_TRUE(view.canCreate);
	EXPECT_TRUE(view.stages.empty());
	view = Create();
	EXPECT_FALSE(view.readOnly);
	EXPECT_FALSE(view.canCreate);
	EXPECT_GT(view.target.shaderUid, 0);
	EXPECT_FALSE(view.stages.front().unit->code.empty());
	EXPECT_TRUE(view.stages.front().unit->parsed.ast.tree.empty());
	EXPECT_FALSE(view.stages.front().unit->graph);
	EXPECT_FALSE(view.stages.front().unit->parsed.uniform_list.empty());
	const auto uid = view.target.shaderUid;
	editor.GetOperations().Undo();
	EXPECT_TRUE(editor.GetActiveShaderView().readOnly);
	editor.GetOperations().Redo();
	EXPECT_EQ(editor.GetActiveShaderView().target.shaderUid, uid);
	Select("geometry");
	view = editor.GetActiveShaderView();
	EXPECT_TRUE(view.stages.empty());
	auto mesh = editor.GetResourceManager().Load<neurus::Mesh>();
	editor.GetScene().UseMesh(mesh);
	editor.GetEventQueue().Emit(neurus::editor::intent::SelectObject{mesh->GetObjectID(), 0});
	view = editor.GetActiveShaderView();
	EXPECT_EQ(view.target.objectUid, mesh->GetObjectID());
	EXPECT_EQ(view.target.graphUid, 0);
	EXPECT_TRUE(editor.GetRenderGraph().selections.GetActiveObject().empty());
	EXPECT_TRUE(view.stages.empty());
	view = Create();
	EXPECT_FALSE(view.readOnly);
	EXPECT_GT(view.target.shaderUid, 0);
	ASSERT_EQ(view.stages.size(), 2u);
	for (const auto& stage : view.stages)
	{
		EXPECT_FALSE(stage.unit->parsed.ast.tree.empty());
		EXPECT_TRUE(stage.unit->graph);
	}
}

TEST_F(ActiveShaderTest, PooledEditsSurviveSelectionAndCompileOnlyOnRequest)
{
	auto view = Create();
	const auto target = view.target;
	const auto stage = neurus::ShaderType::COMPUTE;
	const auto shader = editor.GetResourceManager().Get<neurus::ShaderData>(target.shaderUid);
	ASSERT_TRUE(shader);
	const auto before = shader->GetStage(stage);
	const int gpuVersion = shader->GetVersion();
	const auto history = editor.GetHistory().undo.size();
	sink.requests.clear();
	Code(target, stage, "#version 450\nvoid main() { invalid; }");
	EXPECT_EQ(editor.GetHistory().undo.size(), history + 1);
	EXPECT_EQ(shader->GetStage(stage).code, "#version 450\nvoid main() { invalid; }");
	EXPECT_EQ(shader->GetStage(stage).spv, before.spv);
	EXPECT_TRUE(sink.requests.empty());
	Select("geometry");
	Select("compose");
	EXPECT_EQ(editor.GetActiveShaderView().stages.front().unit->code, "#version 450\nvoid main() { invalid; }");
	editor.OnUIEvent(neurus::editor::intent::CompileEditorShader{target, stage, false});
	editor.Edit();
	EXPECT_FALSE(editor.GetActiveShaderView().error.empty());
	EXPECT_FALSE(shader->GetStage(stage).compileError.empty());
	EXPECT_EQ(shader->GetVersion(), gpuVersion);
	EXPECT_EQ(shader->GetStage(stage).code, "#version 450\nvoid main() { invalid; }");
	EXPECT_EQ(shader->GetStage(stage).spv, before.spv);
	EXPECT_TRUE(std::ranges::none_of(sink.requests, [](const auto& r) {
		return std::holds_alternative<neurus::render::UploadShaderRequest>(r)
		    || std::holds_alternative<neurus::render::CompileRenderGraphRequest>(r);
	}));
	std::string tinted = before.code;
	// Tint the final color read, not the earlier emission accumulation assignment.
	const auto position = tinted.rfind("hdrSample.rgb");
	ASSERT_NE(position, std::string::npos);
	tinted.replace(position, std::string("hdrSample.rgb").size(), "hdrSample.rgb * vec3(1.0, 0.25, 0.25)");
	Code(target, stage, tinted);
	editor.OnUIEvent(neurus::editor::intent::CompileEditorShader{target, stage, false});
	editor.Edit();
	EXPECT_TRUE(editor.GetActiveShaderView().error.empty()) << editor.GetActiveShaderView().error;
	EXPECT_NE(shader->GetStage(stage).spv, before.spv);
	EXPECT_TRUE(std::ranges::any_of(sink.requests, [](const auto& r) {
		return std::holds_alternative<neurus::render::UploadShaderRequest>(r);
	}));
	const auto compiled = shader->GetStage(stage).spv;
	EXPECT_GT(shader->GetVersion(), gpuVersion);
	EXPECT_TRUE(shader->GetStage(stage).compileError.empty());
	editor.GetOperations().Undo();
	EXPECT_EQ(shader->GetStage(stage).spv, before.spv);
	EXPECT_EQ(editor.GetActiveShaderView().stages.front().unit->code, tinted);
	editor.GetOperations().Redo();
	EXPECT_EQ(shader->GetStage(stage).spv, compiled);
}

TEST_F(ActiveShaderTest, GranularPooledHistoryDoesNotPublishOrCompile)
{
	const auto view = Create();
	const auto target = view.target;
	const auto stage = neurus::ShaderType::COMPUTE;
	const auto shader = editor.GetResourceManager().Get<neurus::ShaderData>(target.shaderUid);
	const auto before = shader->GetStage(stage);
	const auto count = view.stages.front().unit->parsed.uniform_list.size();
	const auto history = editor.GetHistory().undo.size();
	sink.requests.clear();
	editor.OnUIEvent(neurus::editor::intent::AddEditorShaderField{target, stage, neurus::ShaderSection::Uniforms, -1});
	editor.OnUIEvent(neurus::editor::intent::SetEditorShaderField{target, stage, neurus::ShaderSection::Uniforms,
			static_cast<int>(count), -1, "name", "draftUniform"});
	Code(target, stage, "incomplete source");
	EXPECT_EQ(editor.GetHistory().undo.size(), history + 3);
	for (int i = 0; i < 3; ++i)
		editor.GetOperations().Undo();
	EXPECT_EQ(editor.GetActiveShaderView().stages.front().unit->code, before.code);
	EXPECT_EQ(editor.GetActiveShaderView().stages.front().unit->parsed.uniform_list.size(), count);
	for (int i = 0; i < 3; ++i)
		editor.GetOperations().Redo();
	const auto* draft = editor.GetActiveShaderView().stages.front().unit;
	EXPECT_EQ(draft->code, "incomplete source");
	ASSERT_EQ(draft->parsed.uniform_list.size(), count + 1);
	EXPECT_EQ(draft->parsed.uniform_list.back().name, "draftUniform");
	EXPECT_EQ(shader->GetStage(stage).code, "incomplete source");
	EXPECT_EQ(shader->GetStage(stage).spv, before.spv);
	EXPECT_EQ(shader->GetStage(stage).parsed.uniform_list, draft->parsed.uniform_list);
	EXPECT_EQ(draft, &shader->GetStage(stage));
	EXPECT_TRUE(sink.requests.empty());
}

TEST_F(ActiveShaderTest, StructureRenameRefreshesGraphAndPreservesConnectionsAcrossUndoRedo)
{
	const auto target = Create().target;
	const auto stage = neurus::ShaderType::COMPUTE;
	const auto shader = editor.GetResourceManager().Get<neurus::ShaderData>(target.shaderUid);
	const auto& unit = shader->GetStage(stage);
	ASSERT_FALSE(unit.parsed.uniform_list.empty());
	const auto oldName = unit.parsed.uniform_list.front().name;
	const auto graphView = editor.GetRenderGraphView();
	const auto node = std::ranges::find_if(graphView.graph->nodes, [](const auto& n) { return n->name == "compose"; });
	ASSERT_NE(node, graphView.graph->nodes.end());
	const auto input = std::ranges::find_if((*node)->inputs, [&](const auto& p) { return p->name == oldName; });
	ASSERT_NE(input, (*node)->inputs.end());
	const auto* socket = input->get();
	const auto* producer = socket->incoming.from;
	ASSERT_NE(producer, nullptr);
	sink.requests.clear();
	editor.OnUIEvent(neurus::editor::intent::SetEditorShaderField{target, stage, neurus::ShaderSection::Uniforms,
		0, -1, "name", "unfinishedInput"});
	editor.Edit();
	EXPECT_GT(editor.GetRenderGraphView().revision, graphView.revision);
	EXPECT_EQ(socket->name, "unfinishedInput");
	EXPECT_EQ(socket->incoming.from, producer);
	EXPECT_TRUE(sink.requests.empty());
	editor.GetOperations().Undo();
	EXPECT_EQ(socket->name, oldName);
	EXPECT_EQ(socket->incoming.from, producer);
	editor.GetOperations().Redo();
	EXPECT_EQ(socket->name, "unfinishedInput");
	EXPECT_EQ(socket->incoming.from, producer);
}

TEST_F(ActiveShaderTest, InvalidStructureImmediatelyUpdatesMetadataAndGraphDiagnostics)
{
	const auto target = Create().target;
	const auto stage = neurus::ShaderType::COMPUTE;
	const auto shader = editor.GetResourceManager().Get<neurus::ShaderData>(target.shaderUid);
	const auto revision = editor.GetRenderGraphView().revision;
	const auto& unit = shader->GetStage(stage);
	ASSERT_FALSE(unit.parsed.uniform_list.empty());
	sink.requests.clear();
	editor.OnUIEvent(neurus::editor::intent::SetEditorShaderField{target, stage, neurus::ShaderSection::Uniforms,
		0, -1, "type", "float"});
	editor.Edit();
	const auto view = editor.GetRenderGraphView();
	EXPECT_GT(view.revision, revision);
	EXPECT_FALSE(neurus::ValidateCPUGraph(*view.graph, *view.catalog).empty());
	const auto upload = neurus::render::MakeUploadShaderRequest(*shader);
	EXPECT_EQ(upload.stages.at(stage).parsed.uniform_list.front().type, neurus::ParaType::FLOAT);
	Code(target, stage, "invalid shader source");
	editor.OnUIEvent(neurus::editor::intent::CompileEditorShader{target, stage, false});
	editor.Edit();
	EXPECT_FALSE(editor.GetActiveShaderView().error.empty());
	EXPECT_EQ(unit.parsed.uniform_list.front().type, neurus::ParaType::FLOAT);
	EXPECT_FALSE(neurus::ValidateCPUGraph(*view.graph, *view.catalog).empty());
	EXPECT_TRUE(sink.requests.empty());
}

TEST_F(ActiveShaderTest, SerializedCompileUndoRestoresBytecodeAndEditableStructure)
{
	const auto target = Create().target;
	const auto stage = neurus::ShaderType::COMPUTE;
	const auto shader = editor.GetResourceManager().Get<neurus::ShaderData>(target.shaderUid);
	const auto before = shader->GetStage(stage);
	ASSERT_FALSE(before.parsed.uniform_list.empty());
	editor.OnUIEvent(neurus::editor::intent::SetEditorShaderField{target, stage, neurus::ShaderSection::Uniforms,
		0, -1, "name", "unfinishedInput"});
	auto tinted = before.code;
	// Tint the final color read, not the earlier emission accumulation assignment.
	const auto position = tinted.rfind("hdrSample.rgb");
	ASSERT_NE(position, std::string::npos);
	tinted.replace(position, std::string("hdrSample.rgb").size(), "hdrSample.rgb * vec3(1.0, 0.25, 0.25)");
	Code(target, stage, tinted);
	editor.OnUIEvent(neurus::editor::intent::CompileEditorShader{target, stage, false});
	editor.Edit();
	ASSERT_TRUE(editor.GetActiveShaderView().error.empty()) << editor.GetActiveShaderView().error;
	const auto compiled = shader->GetStage(stage).spv;
	ASSERT_NE(compiled, before.spv);

	const auto historySize = editor.GetHistory().undo.size();
	std::stringstream stream;
	neurus::project::HistoryComponent history(editor.GetOperations());
	{
		cereal::JSONOutputArchive output(stream);
		history.Save(output);
	}
	{
		cereal::JSONInputArchive input(stream);
		history.Load(input);
	}
	ASSERT_EQ(editor.GetHistory().undo.size(), historySize);
	ASSERT_NO_THROW(editor.GetOperations().Undo());
	const auto& restored = shader->GetStage(stage);
	EXPECT_EQ(restored.code, tinted);
	EXPECT_EQ(restored.spv, before.spv);
	EXPECT_TRUE(restored.compileDirty);
	// Source assignment already replaced the unfinished interface before compilation.
	EXPECT_EQ(restored.parsed.uniform_list.front().name, before.parsed.uniform_list.front().name);
	EXPECT_TRUE(restored.parsed.ast.error.empty()) << restored.parsed.ast.error;
	EXPECT_FALSE(restored.parsed.ast.graph);
	EXPECT_FALSE(restored.graph);
	ASSERT_NO_THROW(editor.GetOperations().Redo());
	EXPECT_EQ(shader->GetStage(stage).spv, compiled);
}

TEST_F(ActiveShaderTest, MissingStageArtifactsKeepHistoryAndRemainUncompiledAfterResaving)
{
	const auto target = Create().target;
	const auto stage = neurus::ShaderType::COMPUTE;
	const auto shader = editor.GetResourceManager().Get<neurus::ShaderData>(target.shaderUid);
	const auto before = shader->GetStage(stage);
	auto tinted = before.code;
	// Tint the final color read, not the earlier emission accumulation assignment.
	const auto position = tinted.rfind("hdrSample.rgb");
	ASSERT_NE(position, std::string::npos);
	tinted.replace(position, std::string("hdrSample.rgb").size(), "hdrSample.rgb * vec3(1.0, 0.25, 0.25)");
	editor.GetEventQueue().Emit(neurus::editor::intent::SetShaderUnitCode{
		target.shaderUid, static_cast<int>(stage), tinted});
	editor.OnUIEvent(neurus::editor::intent::CompileEditorShader{target, stage, false});
	editor.Edit();
	ASSERT_TRUE(editor.GetActiveShaderView().error.empty()) << editor.GetActiveShaderView().error;
	const auto compiled = shader->GetStage(stage).spv;
	ASSERT_NE(compiled, before.spv);
	const auto historySize = editor.GetHistory().undo.size();
	neurus::project::HistoryComponent history(editor.GetOperations());
	auto save = [&]() {
		std::ostringstream stream;
		{
			cereal::JSONOutputArchive output(stream);
			history.Save(output);
		}
		return stream.str();
	};
	const auto current = nlohmann::json::parse(save());
	for (const auto missing : {std::pair{true, true}, std::pair{true, false}, std::pair{false, true}})
	{
		SCOPED_TRACE(::testing::PrintToString(missing));
		auto missingArtifacts = current;
		RemoveHistoryArtifacts(missingArtifacts, missing.first, missing.second);
		history.LoadJson(missingArtifacts.dump());
		ASSERT_EQ(editor.GetHistory().undo.size(), historySize);
		// Saving the defaults must preserve the absence of compiled artifacts.
		history.LoadJson(save());
		ASSERT_EQ(editor.GetHistory().undo.size(), historySize);
		sink.requests.clear();
		editor.GetOperations().Undo();
		EXPECT_EQ(shader->GetStage(stage).code, tinted);
		EXPECT_EQ(shader->GetStage(stage).spv, missing.first ? std::vector<uint32_t>{} : before.spv);
		ASSERT_EQ(editor.GetHistory().redo.size(), 1u);
		EXPECT_EQ(std::ranges::any_of(sink.requests, [&](const auto& request) {
			const auto* upload = std::get_if<neurus::render::UploadShaderRequest>(&request);
			return upload && upload->stages.at(stage).spv == before.spv;
		}), !missing.first);
		// The inverse on the redo stack carries the same defaulted artifacts.
		history.LoadJson(save());
		editor.GetOperations().Redo();
		EXPECT_EQ(shader->GetStage(stage).code, tinted);
		EXPECT_EQ(shader->GetStage(stage).spv, missing.second ? std::vector<uint32_t>{} : compiled);
		EXPECT_EQ(editor.GetHistory().undo.size(), historySize);
	}
}

TEST(PassShaderEditing, MalformedPresentArtifactsAreNotTreatedAsMissing)
{
	neurus::SetPassShaderStageOp operation;
	std::ostringstream stream;
	{
		cereal::JSONOutputArchive output(stream);
		output(cereal::make_nvp("operation", operation));
	}
	const auto saved = nlohmann::json::parse(stream.str());
	for (const auto* field : {"beforeSpv", "afterSpv"})
		for (const auto& invalid : {nlohmann::json("invalid"), nlohmann::json::array({"invalid"})})
		{
			SCOPED_TRACE(field);
			auto corrupt = saved;
			corrupt["operation"][field] = invalid;
			std::istringstream input(corrupt.dump());
			cereal::JSONInputArchive archive(input);
			neurus::SetPassShaderStageOp restored;
			EXPECT_THROW(archive(cereal::make_nvp("operation", restored)), cereal::Exception);
		}
}

TEST_F(ActiveShaderTest, FirstGraphCompileUndoRestoresMissingArtifactAndBuiltinFallback)
{
	const auto target = Create().target;
	const auto stage = neurus::ShaderType::COMPUTE;
	const auto shader = editor.GetResourceManager().Get<neurus::ShaderData>(target.shaderUid);
	auto source = shader->GetStage(stage).code + "\n// edited after reopening\n";
	shader->GetStage(stage).spv.clear();
	Code(target, stage, source);
	ASSERT_FALSE(shader->IsValid());
	sink.requests.clear();
	editor.OnUIEvent(neurus::editor::intent::CompileEditorShader{target, stage, false});
	editor.Edit();
	ASSERT_TRUE(editor.GetActiveShaderView().error.empty()) << editor.GetActiveShaderView().error;
	ASSERT_TRUE(shader->IsValid());
	const auto compiled = shader->GetStage(stage).spv;
	EXPECT_TRUE(std::ranges::any_of(sink.requests, [&](const auto& request) {
		const auto* upload = std::get_if<neurus::render::UploadShaderRequest>(&request);
		return upload && upload->shaderId == target.shaderUid;
	}));
	// A saved empty beforeSpv must remain uncompiled after loading.
	std::stringstream saved;
	neurus::project::HistoryComponent history(editor.GetOperations());
	const auto historySize = editor.GetHistory().undo.size();
	{
		cereal::JSONOutputArchive output(saved);
		history.Save(output);
	}
	{
		cereal::JSONInputArchive input(saved);
		history.Load(input);
	}
	ASSERT_EQ(editor.GetHistory().undo.size(), historySize);

	sink.requests.clear();
	ASSERT_NO_THROW(editor.GetOperations().Undo());
	EXPECT_TRUE(shader->GetStage(stage).spv.empty());
	EXPECT_EQ(shader->GetStage(stage).code, source);
	EXPECT_FALSE(shader->IsValid());
	EXPECT_TRUE(std::ranges::none_of(sink.requests, [&](const auto& request) {
		const auto* upload = std::get_if<neurus::render::UploadShaderRequest>(&request);
		return upload && upload->shaderId == target.shaderUid;
	}));
	const neurus::render::CompileRenderGraphRequest* publication = nullptr;
	for (const auto& request : sink.requests)
		if (const auto* graph = std::get_if<neurus::render::CompileRenderGraphRequest>(&request))
			publication = graph;
	ASSERT_NE(publication, nullptr);
	EXPECT_FALSE(publication->shaders.contains("compose"));

	sink.requests.clear();
	ASSERT_NO_THROW(editor.GetOperations().Redo());
	EXPECT_EQ(shader->GetStage(stage).spv, compiled);
	EXPECT_EQ(shader->GetStage(stage).code, source);
	EXPECT_TRUE(shader->IsValid());
	EXPECT_TRUE(std::ranges::any_of(sink.requests, [&](const auto& request) {
		const auto* graph = std::get_if<neurus::render::CompileRenderGraphRequest>(&request);
		return graph && graph->shaders.contains("compose")
		    && graph->shaders.at("compose").uid == target.shaderUid;
	}));
}

TEST_F(ActiveShaderTest, FirstMeshCompileUndoDoesNotUploadOrWarmMissingArtifact)
{
	auto mesh = editor.GetResourceManager().Load<neurus::Mesh>();
	editor.GetScene().UseMesh(mesh);
	editor.GetEventQueue().Emit(neurus::editor::intent::SelectObject{mesh->GetObjectID(), 0});
	const auto target = Create().target;
	const auto shader = editor.GetResourceManager().Get<neurus::ShaderData>(target.shaderUid);
	const auto stage = neurus::ShaderType::FRAGMENT;
	const auto source = shader->GetStage(stage).code + "\n// edited after reopening\n";
	shader->GetStage(stage).spv.clear();
	Code(target, stage, source);
	ASSERT_FALSE(shader->IsValid());
	editor.OnUIEvent(neurus::editor::intent::CompileEditorShader{target, stage, false});
	editor.Edit();
	ASSERT_TRUE(editor.GetActiveShaderView().error.empty()) << editor.GetActiveShaderView().error;
	ASSERT_TRUE(shader->IsValid());
	const auto compiled = shader->GetStage(stage).spv;
	sink.requests.clear();
	ASSERT_NO_THROW(editor.GetOperations().Undo());
	EXPECT_TRUE(shader->GetStage(stage).spv.empty());
	EXPECT_EQ(shader->GetStage(stage).code, source);
	EXPECT_TRUE(std::ranges::none_of(sink.requests, [](const auto& request) {
		return std::holds_alternative<neurus::render::UploadShaderRequest>(request)
		    || std::holds_alternative<neurus::render::EnsurePipelineRequest>(request);
	}));
	ASSERT_NO_THROW(editor.GetOperations().Redo());
	EXPECT_EQ(shader->GetStage(stage).spv, compiled);
	EXPECT_TRUE(std::ranges::any_of(sink.requests, [](const auto& request) {
		return std::holds_alternative<neurus::render::EnsurePipelineRequest>(request);
	}));
}

TEST_F(ActiveShaderTest, StaleProjectAndReplacedShaderRequestsAreIgnored)
{
	const auto target = Create().target;
	editor.GetEventQueue().Emit(neurus::editor::intent::SetRenderGraphShader{"compose", std::nullopt});
	Code(target, neurus::ShaderType::COMPUTE, "must not edit detached shader");
	EXPECT_TRUE(editor.GetActiveShaderView().readOnly);
	const auto staleCreate = editor.GetActiveShaderView().target;
	editor.NewScene();
	editor.OnUIEvent(neurus::editor::intent::CreateEditorShader{staleCreate});
	Code(target, neurus::ShaderType::COMPUTE, "must not edit replacement project");
	EXPECT_TRUE(editor.GetActiveShaderView().stages.empty());
	EXPECT_FALSE(editor.GetRenderGraphView().graph);
	EXPECT_FALSE(editor.IsDirty());
}

TEST_F(ActiveShaderTest, NewProjectCancelsTypingWithoutRecordingAnOldShaderEdit)
{
	const auto target = Create().target;
	const auto stage = neurus::ShaderType::COMPUTE;
	editor.OnUIEvent(neurus::editor::intent::BeginEditorShaderEdit{target, stage});
	editor.OnUIEvent(neurus::editor::intent::SetEditorShaderCode{target, stage, "unfinished source"});
	editor.Edit();
	editor.NewScene();
	editor.OnUIEvent(neurus::editor::intent::EndEditorShaderEdit{target, stage});
	editor.GetEventQueue().Emit(neurus::editor::event::ShaderEditingFinishRequested{});
	editor.Edit();
	EXPECT_TRUE(editor.GetHistory().undo.empty());
	EXPECT_TRUE(editor.GetActiveShaderView().stages.empty());
	EXPECT_FALSE(editor.IsDirty());
}

TEST_F(ActiveShaderTest, MeshCompileUsesTheSamePooledFlowAndWarmsItsPipeline)
{
	auto mesh = editor.GetResourceManager().Load<neurus::Mesh>();
	editor.GetScene().UseMesh(mesh);
	editor.GetEventQueue().Emit(neurus::editor::intent::SelectObject{mesh->GetObjectID(), 0});
	const auto target = Create().target;
	const auto shader = editor.GetResourceManager().Get<neurus::ShaderData>(target.shaderUid);
	ASSERT_TRUE(shader);
	const auto stage = neurus::ShaderType::FRAGMENT;
	const auto before = shader->GetStage(stage);
	const auto& nodes = before.parsed.ast.nodes;
	const auto output = std::ranges::find_if(nodes, [](const auto& node) {
		return node.expression && node.source == "gAlbedo";
	});
	ASSERT_NE(output, nodes.end());
	const auto assignment = std::ranges::find_if(nodes, [&](const auto& node) {
		return node.id == output->parent;
	});
	ASSERT_NE(assignment, nodes.end());
	ASSERT_EQ(assignment->inputs.size(), 2u);
	EXPECT_EQ(assignment->inputs.front().node, output->id);
	const auto value = std::ranges::find_if(nodes, [&](const auto& node) {
		return node.id == assignment->inputs.back().node;
	});
	ASSERT_NE(value, nodes.end());
	EXPECT_EQ(value->label, "vec4");
	ASSERT_EQ(value->inputs.size(), 4u);
	for (const auto& input : value->inputs)
	{
		const auto argument = std::ranges::find_if(nodes, [&](const auto& node) { return node.id == input.node; });
		ASSERT_NE(argument, nodes.end());
		EXPECT_DOUBLE_EQ(std::stod(argument->source), 1.0);
	}
	// Change the constructor operand independently of the emitter's float spelling.
	const auto code = neurus::ShaderAstBackend::Replace(before.parsed.ast, value->id, "vec4(1.0, 0.25, 0.25, 1.0)");
	sink.requests.clear();
	Code(target, stage, code);
	EXPECT_EQ(shader->GetStage(stage).spv, before.spv);
	EXPECT_TRUE(sink.requests.empty());
	editor.OnUIEvent(neurus::editor::intent::CompileEditorShader{target, stage, false});
	editor.Edit();
	EXPECT_TRUE(editor.GetActiveShaderView().error.empty()) << editor.GetActiveShaderView().error;
	EXPECT_NE(shader->GetStage(stage).spv, before.spv);
	EXPECT_TRUE(std::ranges::any_of(sink.requests, [](const auto& r) {
		return std::holds_alternative<neurus::render::EnsurePipelineRequest>(r);
	}));
	editor.GetOperations().Undo();
	EXPECT_EQ(shader->GetStage(stage).spv, before.spv);
}

TEST_F(ActiveShaderTest, MismatchedOwnerCannotEditAnotherShader)
{
	auto target = Create().target;
	Select("fxaa");
	const auto other = Create();
	target.shaderUid = other.target.shaderUid;
	const auto source = other.stages.front().unit->code;
	const auto history = editor.GetHistory().undo.size();
	editor.OnUIEvent(neurus::editor::intent::SetEditorShaderCode{
		target, neurus::ShaderType::COMPUTE, "wrong shader"});
	editor.Edit();
	EXPECT_EQ(editor.GetActiveShaderView().stages.front().unit->code, source);
	EXPECT_EQ(editor.GetHistory().undo.size(), history);
}

TEST_F(ActiveShaderTest, SharedShaderOwnersSeeTheSameSourceAndDiagnostics)
{
	auto first = editor.GetResourceManager().Load<neurus::Mesh>();
	editor.GetScene().UseMesh(first);
	editor.GetEventQueue().Emit(neurus::editor::intent::SelectObject{first->GetObjectID(), 0});
	const auto target = Create().target;
	auto second = editor.GetResourceManager().Load<neurus::Mesh>();
	second->o_shader = first->o_shader;
	editor.GetScene().UseMesh(second);
	const auto stage = neurus::ShaderType::VERTEX;
	Code(target, stage, "invalid shared shader source");
	editor.OnUIEvent(neurus::editor::intent::CompileEditorShader{target, stage, false});
	editor.Edit();
	const auto error = editor.GetActiveShaderView().error;
	ASSERT_FALSE(error.empty());
	editor.GetEventQueue().Emit(neurus::editor::intent::SelectObject{second->GetObjectID(), 0});
	const auto view = editor.GetActiveShaderView();
	EXPECT_EQ(view.target.objectUid, second->GetObjectID());
	EXPECT_EQ(view.target.shaderUid, target.shaderUid);
	EXPECT_EQ(view.error, error);
	ASSERT_FALSE(view.stages.empty());
	EXPECT_EQ(view.stages.front().unit->code, "invalid shared shader source");
}

TEST_F(ActiveShaderTest, SelectionFinishesTypingBeforeRecordingItsOwnHistory)
{
	const auto view = Create();
	const auto target = view.target;
	const auto source = view.stages.front().unit->code;
	const auto stage = neurus::ShaderType::COMPUTE;
	editor.OnUIEvent(neurus::editor::intent::BeginEditorShaderEdit{target, stage});
	editor.OnUIEvent(neurus::editor::intent::SetEditorShaderCode{target, stage, "pending draft"});
	editor.Edit();
	Select("geometry");
	// A delayed focus-out belongs to the old target and must not reorder history.
	editor.OnUIEvent(neurus::editor::intent::EndEditorShaderEdit{target, stage});
	editor.Edit();
	editor.GetOperations().Undo();
	EXPECT_EQ(editor.GetActiveShaderView().target, target);
	EXPECT_EQ(editor.GetActiveShaderView().stages.front().unit->code, "pending draft");
	editor.GetOperations().Undo();
	EXPECT_EQ(editor.GetActiveShaderView().stages.front().unit->code, source);
}

TEST_F(ActiveShaderTest, ComputationEditsShareHistoryAndRejectStaleRevisions)
{
	const auto target = Create().target;
	const auto stage = neurus::ShaderType::COMPUTE;
	const auto shader = editor.GetResourceManager().Get<neurus::ShaderData>(target.shaderUid);
	ASSERT_TRUE(shader);
	const auto bytecode = shader->GetStage(stage).spv;
	std::string source = shader->GetStage(stage).code;
	const auto main = source.find("void main");
	ASSERT_NE(main, std::string::npos);
	source.insert(main, "float graphValue() { return 0.375; }\n");
	Code(target, stage, source);
	const auto& unit = shader->GetStage(stage);
	ASSERT_TRUE(unit.parsed.ast.error.empty()) << unit.parsed.ast.error;
	EXPECT_TRUE(unit.parsed.ast.tree.empty());
	EXPECT_FALSE(unit.graph);
	const auto beforeCreation = editor.GetHistory().undo.size();
	sink.requests.clear();
	editor.OnUIEvent(neurus::editor::intent::CreateEditorShaderGraph{target});
	editor.Edit();
	ASSERT_TRUE(unit.graph) << editor.GetActiveShaderView().error;
	EXPECT_EQ(unit.code, source);
	EXPECT_EQ(unit.spv, bytecode);
	EXPECT_TRUE(sink.requests.empty());
	EXPECT_EQ(editor.GetHistory().undo.size(), beforeCreation + 1);
	editor.GetOperations().Undo();
	EXPECT_FALSE(unit.graph);
	EXPECT_TRUE(unit.parsed.ast.tree.empty());
	editor.GetOperations().Redo();
	ASSERT_TRUE(unit.graph);
	EXPECT_EQ(unit.code, source);
	const auto value = std::ranges::find_if(unit.graph->nodes, [](const auto& node) {
		return node->data.kind == neurus::ShaderNodeKind::Output && !node->inputs.empty()
			&& node->inputs.front()->data.defaultValue == "0.375";
	});
	ASSERT_NE(value, unit.graph->nodes.end());
	neurus::editor::intent::EditEditorShaderGraph edit;
	edit.target = target;
	edit.stage = stage;
	edit.revision = unit.GetVersion();
	edit.edit.kind = neurus::ShaderGraphEditKind::SetDefault;
	edit.edit.node = (*value)->data.id;
	edit.edit.function = (*value)->data.function;
	edit.edit.input = (*value)->inputs.front()->data.id;
	edit.edit.value = "0.625";
	const auto history = editor.GetHistory().undo.size();
	sink.requests.clear();
	editor.OnUIEvent(edit);
	editor.Edit();
	const auto changed = shader->GetStage(stage).code;
	EXPECT_EQ(changed, source);
	EXPECT_TRUE(shader->GetStage(stage).compileDirty);
	EXPECT_EQ(shader->GetStage(stage).graph->Find(edit.edit.node)->inputs.front()->data.defaultValue, "0.625");
	EXPECT_EQ(editor.GetHistory().undo.size(), history + 1);
	EXPECT_EQ(shader->GetStage(stage).spv, bytecode);
	EXPECT_TRUE(sink.requests.empty());
	// A stable node identity does not authorize an edit against an outdated document revision.
	edit.edit.value = "0.875";
	editor.OnUIEvent(edit);
	editor.Edit();
	EXPECT_EQ(shader->GetStage(stage).code, changed);
	EXPECT_EQ(editor.GetHistory().undo.size(), history + 1);
	editor.GetOperations().Undo();
	EXPECT_EQ(shader->GetStage(stage).code, source);
	EXPECT_EQ(shader->GetStage(stage).graph->Find(edit.edit.node)->inputs.front()->data.defaultValue, "0.375");
	editor.GetOperations().Redo();
	EXPECT_EQ(shader->GetStage(stage).code, changed);
	EXPECT_EQ(shader->GetStage(stage).graph->Find(edit.edit.node)->inputs.front()->data.defaultValue, "0.625");
	EXPECT_EQ(shader->GetStage(stage).spv, bytecode);
	EXPECT_TRUE(sink.requests.empty());
	Code(target, stage, "#version 450\nvoid main() { float value = ; }");
	ASSERT_FALSE(shader->GetStage(stage).parsed.ast.error.empty());
	ASSERT_TRUE(shader->GetStage(stage).parsed.ast.tree.empty());
	edit.revision = shader->GetStage(stage).GetVersion();
	const auto invalidSource = shader->GetStage(stage).code;
	const auto invalidHistory = editor.GetHistory().undo.size();
	editor.OnUIEvent(edit);
	editor.Edit();
	EXPECT_EQ(shader->GetStage(stage).code, invalidSource);
	EXPECT_EQ(editor.GetHistory().undo.size(), invalidHistory);
}

TEST_F(ActiveShaderTest, CodeDraftRefreshesExistingComputationGraphBeforeAnotherGraphEdit)
{
	const auto target = Create().target;
	const auto stage = neurus::ShaderType::COMPUTE;
	const auto shader = editor.GetResourceManager().Get<neurus::ShaderData>(target.shaderUid);
	ASSERT_TRUE(shader);
	const auto bytecode = shader->GetStage(stage).spv;
	auto source = shader->GetStage(stage).code;
	const auto main = source.find("void main");
	ASSERT_NE(main, std::string::npos);
	source.insert(main, "float graphValue() { return 0.375; }\n");
	Code(target, stage, source);
	editor.OnUIEvent(neurus::editor::intent::CreateEditorShaderGraph{target});
	editor.Edit();
	const auto& unit = shader->GetStage(stage);
	ASSERT_TRUE(unit.graph);
	const auto oldGraph = unit.graph;
	auto editedSource = source;
	editedSource.replace(editedSource.find("0.375"), 5, "0.625");
	sink.requests.clear();
	Code(target, stage, editedSource);
	ASSERT_TRUE(unit.parsed.ast.error.empty()) << unit.parsed.ast.error;
	ASSERT_TRUE(unit.graph);
	EXPECT_NE(unit.graph, oldGraph);
	EXPECT_EQ(unit.graph->sourceTree, unit.parsed.ast.tree);
	EXPECT_EQ(unit.code, editedSource);
	EXPECT_EQ(unit.spv, bytecode);
	EXPECT_TRUE(sink.requests.empty());
	const auto value = std::ranges::find_if(unit.graph->nodes, [](const auto& node) {
		return node->data.kind == neurus::ShaderNodeKind::Output && !node->inputs.empty()
			&& node->inputs.front()->data.defaultValue == "0.625";
	});
	ASSERT_NE(value, unit.graph->nodes.end());
	neurus::editor::intent::EditEditorShaderGraph edit;
	edit.target = target;
	edit.stage = stage;
	edit.revision = unit.GetVersion();
	edit.edit.kind = neurus::ShaderGraphEditKind::SetDefault;
	edit.edit.node = (*value)->data.id;
	edit.edit.function = (*value)->data.function;
	edit.edit.input = (*value)->inputs.front()->data.id;
	edit.edit.value = "0.875";
	editor.OnUIEvent(edit);
	editor.Edit();
	EXPECT_EQ(unit.graph->Find(edit.edit.node)->inputs.front()->data.defaultValue, "0.875");
	EXPECT_EQ(unit.code, editedSource);
	EXPECT_EQ(unit.spv, bytecode);
	EXPECT_TRUE(sink.requests.empty());
	editor.GetOperations().Undo();
	EXPECT_EQ(unit.graph->Find(edit.edit.node)->inputs.front()->data.defaultValue, "0.625");
	EXPECT_EQ(unit.code, editedSource);
	editor.GetOperations().Undo();
	EXPECT_EQ(unit.code, source);
	EXPECT_EQ(unit.graph->sourceTree, unit.parsed.ast.tree);
	EXPECT_EQ(unit.spv, bytecode);
}

} // namespace
