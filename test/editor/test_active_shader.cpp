#include <gtest/gtest.h>

#include "asset/ResourceManager.hpp"
#include "asset/data/RenderGraphData.hpp"
#include "asset/data/ShaderData.hpp"
#include "editor/Editor.hpp"
#include "editor/RenderManager.hpp"
#include "editor/events/GraphEvents.hpp"
#include "editor/events/SceneEvents.hpp"
#include "editor/events/ShaderEvents.hpp"
#include "render_api/RenderRequestSink.hpp"
#include "render_api/RenderRequests.hpp"
#include "scene/Mesh.hpp"
#include "scene/Scene.hpp"

#include <algorithm>
#include <variant>

namespace {

class ShaderSink : public neurus::RenderRequestSink
{
public:
	void Post(neurus::RenderRequest&& request) override { requests.push_back(std::move(request)); }
	std::vector<neurus::RenderRequest> requests;
};

class ActiveShaderTest : public ::testing::Test
{
protected:
	void SetUp() override
	{
		editor.Initialize();
		editor.NewScene();
		editor.GetEventQueue().Emit(neurus::RenderGraphCreateRequested{});
		Select("compose");
	}
	void Select(const std::string& name)
	{
		const auto view = editor.GetRenderGraphView();
		editor.OnUIEvent(neurus::GraphDocumentSelectionRequested{
			{view.projectEpoch, view.graph->GetObjectID(), view.revision}, name});
		editor.Edit();
	}
	neurus::ShaderEditorView Create()
	{
		editor.OnUIEvent(neurus::ShaderEditorCreateRequested{editor.GetActiveShaderView().target});
		editor.Edit();
		return editor.GetActiveShaderView();
	}
	void Code(const neurus::ShaderEditorTarget& target, neurus::ShaderType stage, const std::string& code)
	{
		editor.OnUIEvent(neurus::ShaderEditorEditBegin{target, stage});
		editor.OnUIEvent(neurus::ShaderEditorCodeEdited{target, stage, code});
		editor.OnUIEvent(neurus::ShaderEditorEditEnd{target, stage});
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
	ASSERT_EQ(view.stages.size(), 1u);
	EXPECT_EQ(view.stages.front().stage, neurus::ShaderType::COMPUTE);
	const auto source = view.stages.front().unit->code;
	view = Create();
	EXPECT_FALSE(view.readOnly);
	EXPECT_FALSE(view.canCreate);
	EXPECT_GT(view.target.shaderUid, 0);
	EXPECT_EQ(view.stages.front().unit->code, source);
	const auto uid = view.target.shaderUid;
	editor.GetOperations().Undo();
	EXPECT_TRUE(editor.GetActiveShaderView().readOnly);
	editor.GetOperations().Redo();
	EXPECT_EQ(editor.GetActiveShaderView().target.shaderUid, uid);
	Select("geometry");
	view = editor.GetActiveShaderView();
	ASSERT_EQ(view.stages.size(), 2u);
	EXPECT_EQ(view.stages[0].stage, neurus::ShaderType::VERTEX);
	EXPECT_EQ(view.stages[1].stage, neurus::ShaderType::FRAGMENT);
	auto mesh = editor.GetResourceManager().Load<neurus::Mesh>();
	editor.GetScene().UseMesh(mesh);
	editor.GetEventQueue().Emit(neurus::ObjectSelected{mesh->GetObjectID(), 0});
	view = editor.GetActiveShaderView();
	EXPECT_EQ(view.target.objectUid, mesh->GetObjectID());
	EXPECT_EQ(view.target.graphUid, 0);
	EXPECT_TRUE(editor.GetRenderGraph().selections.GetActiveObject().empty());
	EXPECT_EQ(view.stages.size(), 2u);
	view = Create();
	EXPECT_FALSE(view.readOnly);
	EXPECT_GT(view.target.shaderUid, 0);
}

TEST_F(ActiveShaderTest, DraftsSurviveSelectionAndCompileOnlyOnRequest)
{
	auto view = Create();
	const auto target = view.target;
	const auto stage = neurus::ShaderType::COMPUTE;
	const auto shader = editor.GetResourceManager().Get<neurus::ShaderData>(target.shaderUid);
	ASSERT_TRUE(shader);
	const auto before = shader->GetStage(stage);
	const auto history = editor.GetHistory().undo.size();
	sink.requests.clear();
	Code(target, stage, "#version 450\nvoid main() { invalid; }");
	EXPECT_EQ(editor.GetHistory().undo.size(), history + 1);
	EXPECT_EQ(shader->GetStage(stage).code, before.code);
	EXPECT_EQ(shader->GetStage(stage).spv, before.spv);
	EXPECT_TRUE(sink.requests.empty());
	Select("geometry");
	Select("compose");
	EXPECT_EQ(editor.GetActiveShaderView().stages.front().unit->code, "#version 450\nvoid main() { invalid; }");
	editor.OnUIEvent(neurus::ShaderEditorCompileRequested{target, stage, false});
	editor.Edit();
	EXPECT_FALSE(editor.GetActiveShaderView().error.empty());
	EXPECT_EQ(shader->GetStage(stage).code, before.code);
	EXPECT_EQ(shader->GetStage(stage).spv, before.spv);
	EXPECT_TRUE(std::ranges::none_of(sink.requests, [](const auto& r) {
		return std::holds_alternative<neurus::UploadShaderRequest>(r)
		    || std::holds_alternative<neurus::CompileRenderGraphRequest>(r);
	}));
	std::string tinted = before.code;
	const auto position = tinted.find("hdrSample.rgb");
	ASSERT_NE(position, std::string::npos);
	tinted.replace(position, std::string("hdrSample.rgb").size(), "hdrSample.rgb * vec3(1.0, 0.25, 0.25)");
	Code(target, stage, tinted);
	editor.OnUIEvent(neurus::ShaderEditorCompileRequested{target, stage, false});
	editor.Edit();
	EXPECT_TRUE(editor.GetActiveShaderView().error.empty()) << editor.GetActiveShaderView().error;
	EXPECT_NE(shader->GetStage(stage).spv, before.spv);
	EXPECT_TRUE(std::ranges::any_of(sink.requests, [](const auto& r) {
		return std::holds_alternative<neurus::UploadShaderRequest>(r);
	}));
	const auto compiled = shader->GetStage(stage).spv;
	editor.GetOperations().Undo();
	EXPECT_EQ(shader->GetStage(stage).spv, before.spv);
	EXPECT_EQ(editor.GetActiveShaderView().stages.front().unit->code, before.code);
	editor.GetOperations().Redo();
	EXPECT_EQ(shader->GetStage(stage).spv, compiled);
}

TEST_F(ActiveShaderTest, GranularDraftHistoryDoesNotPublishOrCompile)
{
	const auto view = Create();
	const auto target = view.target;
	const auto stage = neurus::ShaderType::COMPUTE;
	const auto shader = editor.GetResourceManager().Get<neurus::ShaderData>(target.shaderUid);
	const auto before = shader->GetStage(stage);
	const auto count = view.stages.front().unit->parsed.uniform_list.size();
	const auto history = editor.GetHistory().undo.size();
	sink.requests.clear();
	editor.OnUIEvent(neurus::ShaderEditorFieldAdded{target, stage, neurus::ShaderSection::Uniforms, -1});
	editor.OnUIEvent(neurus::ShaderEditorStructEdited{target, stage, neurus::ShaderSection::Uniforms,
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
	EXPECT_EQ(shader->GetStage(stage).code, before.code);
	EXPECT_EQ(shader->GetStage(stage).spv, before.spv);
	EXPECT_EQ(shader->GetStage(stage).parsed.uniform_list, before.parsed.uniform_list);
	EXPECT_TRUE(sink.requests.empty());
}

TEST_F(ActiveShaderTest, StaleProjectAndReplacedShaderRequestsAreIgnored)
{
	const auto target = Create().target;
	editor.GetEventQueue().Emit(neurus::RenderGraphShaderRequested{"compose", std::nullopt});
	Code(target, neurus::ShaderType::COMPUTE, "must not edit detached shader");
	EXPECT_TRUE(editor.GetActiveShaderView().readOnly);
	const auto staleCreate = editor.GetActiveShaderView().target;
	editor.NewScene();
	editor.OnUIEvent(neurus::ShaderEditorCreateRequested{staleCreate});
	Code(target, neurus::ShaderType::COMPUTE, "must not edit replacement project");
	EXPECT_TRUE(editor.GetActiveShaderView().stages.empty());
	EXPECT_FALSE(editor.GetRenderGraphView().graph);
	EXPECT_FALSE(editor.IsDirty());
}

TEST_F(ActiveShaderTest, MeshCompileUsesTheSameDraftFlowAndWarmsItsPipeline)
{
	auto mesh = editor.GetResourceManager().Load<neurus::Mesh>();
	editor.GetScene().UseMesh(mesh);
	editor.GetEventQueue().Emit(neurus::ObjectSelected{mesh->GetObjectID(), 0});
	const auto target = Create().target;
	const auto shader = editor.GetResourceManager().Get<neurus::ShaderData>(target.shaderUid);
	ASSERT_TRUE(shader);
	const auto stage = neurus::ShaderType::FRAGMENT;
	const auto before = shader->GetStage(stage);
	auto code = before.code;
	const auto position = code.find("gAlbedo = vec4(1.0, 1.0, 1.0, 1.0)");
	ASSERT_NE(position, std::string::npos);
	code.replace(position, std::string("gAlbedo = vec4(1.0, 1.0, 1.0, 1.0)").size(),
		"gAlbedo = vec4(1.0, 0.25, 0.25, 1.0)");
	sink.requests.clear();
	Code(target, stage, code);
	EXPECT_EQ(shader->GetStage(stage).spv, before.spv);
	EXPECT_TRUE(sink.requests.empty());
	editor.OnUIEvent(neurus::ShaderEditorCompileRequested{target, stage, false});
	editor.Edit();
	EXPECT_TRUE(editor.GetActiveShaderView().error.empty()) << editor.GetActiveShaderView().error;
	EXPECT_NE(shader->GetStage(stage).spv, before.spv);
	EXPECT_TRUE(std::ranges::any_of(sink.requests, [](const auto& r) {
		return std::holds_alternative<neurus::EnsurePipelineRequest>(r);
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
	editor.OnUIEvent(neurus::ShaderEditorCodeEdited{
		target, neurus::ShaderType::COMPUTE, "wrong shader"});
	editor.Edit();
	EXPECT_EQ(editor.GetActiveShaderView().stages.front().unit->code, source);
	EXPECT_EQ(editor.GetHistory().undo.size(), history);
}

TEST_F(ActiveShaderTest, SharedShaderOwnersSeeTheSameDraftAndDiagnostics)
{
	auto first = editor.GetResourceManager().Load<neurus::Mesh>();
	editor.GetScene().UseMesh(first);
	editor.GetEventQueue().Emit(neurus::ObjectSelected{first->GetObjectID(), 0});
	const auto target = Create().target;
	auto second = editor.GetResourceManager().Load<neurus::Mesh>();
	second->o_shader = first->o_shader;
	editor.GetScene().UseMesh(second);
	const auto stage = neurus::ShaderType::VERTEX;
	Code(target, stage, "invalid shared shader source");
	editor.OnUIEvent(neurus::ShaderEditorCompileRequested{target, stage, false});
	editor.Edit();
	const auto error = editor.GetActiveShaderView().error;
	ASSERT_FALSE(error.empty());
	editor.GetEventQueue().Emit(neurus::ObjectSelected{second->GetObjectID(), 0});
	const auto view = editor.GetActiveShaderView();
	EXPECT_EQ(view.target.objectUid, second->GetObjectID());
	EXPECT_EQ(view.target.shaderUid, target.shaderUid);
	EXPECT_EQ(view.error, error);
	ASSERT_FALSE(view.stages.empty());
	EXPECT_EQ(view.stages.front().unit->code, "invalid shared shader source");
}

TEST_F(ActiveShaderTest, SelectionFinishesTheOldDraftBeforeRecordingItsOwnHistory)
{
	const auto view = Create();
	const auto target = view.target;
	const auto source = view.stages.front().unit->code;
	const auto stage = neurus::ShaderType::COMPUTE;
	editor.OnUIEvent(neurus::ShaderEditorEditBegin{target, stage});
	editor.OnUIEvent(neurus::ShaderEditorCodeEdited{target, stage, "pending draft"});
	editor.Edit();
	Select("geometry");
	// A delayed focus-out belongs to the old target and must not reorder history.
	editor.OnUIEvent(neurus::ShaderEditorEditEnd{target, stage});
	editor.Edit();
	editor.GetOperations().Undo();
	EXPECT_EQ(editor.GetActiveShaderView().target, target);
	EXPECT_EQ(editor.GetActiveShaderView().stages.front().unit->code, "pending draft");
	editor.GetOperations().Undo();
	EXPECT_EQ(editor.GetActiveShaderView().stages.front().unit->code, source);
}

} // namespace
