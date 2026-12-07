/**
 * @file test_shader_editor_panel.cpp
 * @brief Shader Editor widgets submit AST edits through Editor history and refresh all modes.
 */
#include <gtest/gtest.h>

#include <QApplication>
#include <QTest>
#include <QTreeWidget>
#include <QTreeWidgetItemIterator>
#include <QComboBox>
#include <QPushButton>
#include <QStackedWidget>
#include <QLabel>
#include <QFocusEvent>
#include <QDialog>
#include <QTimer>
#include <QtNodes/BasicGraphicsScene>

#include "editor/Editor.hpp"
#include "editor/events/GraphEvents.hpp"
#include "editor/events/OperationEvents.hpp"
#include "asset/data/RenderGraphData.hpp"
#include "ui/items/CodeEditor.hpp"
#include "ui/items/NodeEditor.hpp"
#include "ui/models/ShaderExpressionModel.hpp"
#include "editor/controllers/ShaderController.hpp"
#include "editor/events/EventBus.hpp"
#include "editor/events/ShaderEvents.hpp"
#include "editor/operations/OperationManager.hpp"
#include "asset/ResourceManager.hpp"
#include "core/RenderConfig.hpp"
#include "shader/RenderShader.hpp"
#include "shader/ShaderParser.hpp"
#include "asset/data/ShaderData.hpp"
#include "asset/data/shader/ShaderUnit.hpp"
#include "scene/Mesh.hpp"
#include "scene/Scene.hpp"
#include "ui/UIContext.hpp"
#include "ui/panels/ShaderEditorPanel.hpp"

#include <algorithm>
#include <cctype>

using namespace neurus;

namespace {
constexpr const char* kPanelSource = R"glsl(#version 450
layout(location = 0) in vec3 aPosition;
float helper() { return 0.875; }
void main() {
    float a = 0.375;
    float b = 0.625;
    gl_Position = vec4(a + b);
}
)glsl";

std::string Compact(std::string source)
{
    source.erase(std::remove_if(source.begin(), source.end(), [](unsigned char c) { return std::isspace(c); }), source.end());
    return source;
}
}

class ShaderEditorPanelTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        m_controller.Init(m_ctx);
        m_mesh = m_resources.Load<Mesh>();
        auto shader = m_resources.Load<RenderShader>("TestShader", "v.vert.glsl", "f.frag.glsl");
        auto& vertex = shader->GetStage(ShaderType::VERTEX);
        vertex.code = kPanelSource;
        vertex.parsed = ShaderParser::ParseShaderCode(vertex.code, ShaderType::VERTEX);
        ASSERT_TRUE(vertex.parsed.ast.error.empty()) << vertex.parsed.ast.error;
        m_mesh->o_shader = shader;
        m_scene.UseMesh(m_mesh);
        m_scene.selections.Select(m_mesh.get(), false);
        m_uiContext.scene = &m_scene;
        m_uiContext.activeShader.target.projectEpoch = 1;
        m_uiContext.activeShader.target.objectUid = m_mesh->GetObjectID();
        m_uiContext.activeShader.target.shaderUid = shader->GetObjectID();
        m_uiContext.activeShader.readOnly = false;
        m_uiContext.activeShader.stages = {{ShaderType::VERTEX, &vertex}};
        // The real Editor owner-validation path is exercised by the view tests below.
        QObject::connect(&m_panel, &ShaderEditorPanel::astEdited, [this](const auto& e) {
            m_bus.Enqueue(editor::event::ShaderAstEditRequested{e.target.shaderUid, e.stage, e.revision,
                e.kind, e.node, e.source, e.sourceNode, e.input});
        });
        QObject::connect(&m_panel, &ShaderEditorPanel::codeEdited, [this](const auto& e) {
            m_bus.Enqueue(editor::event::ShaderCodeSetRequested{e.target.shaderUid, e.stage, e.code});
        });
        m_panel.resize(800, 600);
        m_panel.show();
        RefreshPanel();
        QApplication::processEvents();
    }

    void RefreshPanel() { m_panel.Refresh(m_uiContext); }
    void Frame() { m_bus.Process(); RefreshPanel(); }
    ShaderUnit& VertexUnit() { return m_mesh->o_shader->GetStage(ShaderType::VERTEX); }

    const ShaderAstNode* Find(const std::string& kind, const std::string& source)
    {
        const auto& nodes = VertexUnit().parsed.ast.nodes;
        const auto found = std::ranges::find_if(nodes, [&](const auto& node) {
            return node.kind == kind && Compact(node.source) == Compact(source);
        });
        return found == nodes.end() ? nullptr : &*found;
    }

    bool SelectStructure(const std::string& id)
    {
        auto* tree = m_panel.findChild<QTreeWidget*>("shaderAstStructureTree");
        if (!tree) return false;
        for (QTreeWidgetItemIterator it(tree); *it; ++it)
            if ((*it)->data(0, Qt::UserRole).toString().toStdString() == id)
            {
                tree->setCurrentItem(*it);
                return true;
            }
        return false;
    }

    EventQueue m_bus;
    Scene m_scene;
    OperationManager m_operations{m_bus};
    ResourceManager m_resources;
    RenderConfig m_config;
    ControllerContext m_ctx{m_bus, m_resources, m_operations,
        [this]() { return &m_scene; }, [this]() { return &m_config; }};
    ShaderController m_controller;
    std::shared_ptr<Mesh> m_mesh;
    UIContext m_uiContext;
    ShaderEditorPanel m_panel;
};

TEST_F(ShaderEditorPanelTest, StructureApplyAndGraphApplyShareUndoAndRefresh)
{
    const auto* declaration = Find("declaration", "layout(location = 0) in vec3 aPosition;");
    ASSERT_NE(declaration, nullptr);
    ASSERT_TRUE(SelectStructure(declaration->id));
    auto* source = m_panel.findChild<CodeEditor*>("shaderStructureNodeSource");
    auto* apply = m_panel.findChild<QPushButton*>("shaderStructureApplyButton");
    ASSERT_NE(source, nullptr);
    ASSERT_NE(apply, nullptr);
    source->setPlainText("layout(location = 0) in vec3 renamed;");
    ASSERT_TRUE(apply->isEnabled());
    apply->click();
    RefreshPanel(); // A frame before dispatch must not discard the local draft.
    EXPECT_NE(source->getCode().find("renamed"), std::string::npos);
    Frame();
    ASSERT_EQ(VertexUnit().parsed.AB_list.size(), 1u);
    EXPECT_EQ(VertexUnit().parsed.AB_list.front().name, "renamed");
    const auto afterStructure = VertexUnit().code;

    auto* modes = m_panel.findChild<QComboBox*>("shaderModeCombo");
    ASSERT_NE(modes, nullptr);
    EXPECT_EQ(modes->count(), 3);
    modes->setCurrentIndex(2);
    auto* functions = m_panel.findChild<QComboBox*>("shaderGraphFunctionCombo");
    auto* canvas = m_panel.findChild<NodeEditor*>("shaderExpressionCanvas");
    ASSERT_NE(functions, nullptr);
    ASSERT_NE(canvas, nullptr);
    ASSERT_EQ(functions->count(), 2);
    const auto* value = Find("expression", "0.375");
    ASSERT_NE(value, nullptr);
    functions->setCurrentIndex(functions->findData(QString::fromStdString(value->function)));
    auto& model = dynamic_cast<ShaderExpressionModel&>(canvas->Scene().graphModel());
    const auto id = model.FindNode(value->id);
    ASSERT_NE(id, QtNodes::InvalidNodeId);
    canvas->nodeSelected(id);
    auto* graphSource = m_panel.findChild<CodeEditor*>("shaderGraphNodeSource");
    auto* graphApply = m_panel.findChild<QPushButton*>("shaderGraphApplyButton");
    ASSERT_NE(graphSource, nullptr);
    ASSERT_NE(graphApply, nullptr);
    EXPECT_EQ(Compact(graphSource->getCode()), "0.375");
    graphSource->setPlainText("0.25");
    graphApply->click();
    Frame();
    EXPECT_NE(Find("expression", "0.25"), nullptr);
    EXPECT_TRUE(VertexUnit().spv.empty()); // Editing does not compile.
    m_operations.Undo();
    RefreshPanel();
    EXPECT_EQ(VertexUnit().code, afterStructure);
    EXPECT_EQ(Compact(graphSource->getCode()), "0.375");
    m_operations.Undo();
    RefreshPanel();
    EXPECT_EQ(VertexUnit().code, kPanelSource);
    EXPECT_FALSE(m_operations.CanUndo());
    m_operations.Redo();
    RefreshPanel();
    EXPECT_EQ(VertexUnit().parsed.AB_list.front().name, "renamed");
}

TEST_F(ShaderEditorPanelTest, GraphConnectionReplacesOperandAndHistoryRestoresIt)
{
    const auto* value = Find("expression", "0.625");
    const auto* sum = Find("expression", "a + b");
    ASSERT_NE(value, nullptr);
    ASSERT_NE(sum, nullptr);
    auto* functions = m_panel.findChild<QComboBox*>("shaderGraphFunctionCombo");
    auto* canvas = m_panel.findChild<NodeEditor*>("shaderExpressionCanvas");
    ASSERT_NE(functions, nullptr);
    ASSERT_NE(canvas, nullptr);
    functions->setCurrentIndex(functions->findData(QString::fromStdString(value->function)));
    auto& model = dynamic_cast<ShaderExpressionModel&>(canvas->Scene().graphModel());
    const QtNodes::ConnectionId link{model.FindNode(value->id), 0, model.FindNode(sum->id), 0};
    ASSERT_TRUE(model.connectionPossible(link));
    canvas->connectionRequested(link);
    Frame();
    EXPECT_NE(Find("expression", "0.625 + b"), nullptr);
    m_operations.Undo();
    RefreshPanel();
    EXPECT_EQ(VertexUnit().code, kPanelSource);
    EXPECT_NE(Find("expression", "a + b"), nullptr);
}

TEST_F(ShaderEditorPanelTest, AppendAndRemoveStatementAreSeparateUndoSteps)
{
    const auto* value = Find("expression", "0.375");
    ASSERT_NE(value, nullptr);
    ASSERT_TRUE(SelectStructure(value->id));
    auto* add = m_panel.findChild<QPushButton*>("shaderStructureAddButton");
    ASSERT_NE(add, nullptr);
    ASSERT_TRUE(add->isEnabled());
    QTimer::singleShot(0, &m_panel, [] {
        auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
        EXPECT_NE(dialog, nullptr);
        if (!dialog) return;
        auto* source = dialog->findChild<CodeEditor*>();
        EXPECT_NE(source, nullptr);
        if (!source) { dialog->reject(); return; }
        source->setPlainText("float extra = 0.125;");
        dialog->accept();
    });
    add->click();
    Frame();
    const auto* statement = Find("statement", "float extra = 0.125;");
    ASSERT_NE(statement, nullptr);
    const auto appended = VertexUnit().code;
    ASSERT_TRUE(SelectStructure(statement->id));
    auto* remove = m_panel.findChild<QPushButton*>("shaderStructureRemoveButton");
    ASSERT_NE(remove, nullptr);
    ASSERT_TRUE(remove->isEnabled());
    remove->click();
    Frame();
    EXPECT_EQ(Find("statement", "float extra = 0.125;"), nullptr);
    m_operations.Undo();
    RefreshPanel();
    EXPECT_EQ(VertexUnit().code, appended);
    m_operations.Undo();
    RefreshPanel();
    EXPECT_EQ(VertexUnit().code, kPanelSource);
}

TEST_F(ShaderEditorPanelTest, InvalidSourceDisablesAstEditingAndUndoRestoresGraph)
{
    auto* code = m_panel.findChild<CodeEditor*>();
    auto* functions = m_panel.findChild<QComboBox*>("shaderGraphFunctionCombo");
    auto* add = m_panel.findChild<QPushButton*>("shaderStructureAddButton");
    auto* diagnostics = m_panel.findChild<QLabel*>("shaderDiagnostics");
    ASSERT_NE(code, nullptr);
    ASSERT_NE(functions, nullptr);
    ASSERT_NE(add, nullptr);
    ASSERT_NE(diagnostics, nullptr);
    code->setPlainText("#version 450\nvoid main() { float broken = ; }");
    Frame();
    EXPECT_FALSE(VertexUnit().parsed.ast.error.empty());
    EXPECT_EQ(functions->count(), 0);
    EXPECT_FALSE(add->isEnabled());
    EXPECT_FALSE(code->isReadOnly());
    EXPECT_FALSE(diagnostics->text().isEmpty());
    m_operations.Undo();
    RefreshPanel();
    EXPECT_EQ(VertexUnit().code, kPanelSource);
    EXPECT_EQ(functions->count(), 2);
    EXPECT_TRUE(add->isEnabled());
}

TEST(ShaderEditorPanelViewTest, ComputeDefaultPreviewUsesSuppliedTargetAndCreatesItsShader)
{
	ShaderEditorPanel panel;
	ShaderUnit unit;
	unit.code = "void main() {}";
	UIContext context;
	context.activeShader.target = {4, 0, 12, "fxaa", 0};
	context.activeShader.label = "Anti-aliasing";
	context.activeShader.canCreate = true;
	context.activeShader.stages = {{ShaderType::COMPUTE, &unit}};
	int edits = 0, creates = 0;
	QObject::connect(&panel, &ShaderEditorPanel::codeEdited, [&](const auto&) { ++edits; });
	QObject::connect(&panel, &ShaderEditorPanel::shaderCreateRequested, [&](const auto& request) {
		EXPECT_EQ(request.target, context.activeShader.target);
		++creates;
	});
	panel.Refresh(context);
	panel.show();
	QApplication::processEvents();
	auto* stage = panel.findChild<QComboBox*>("shaderStageCombo");
	ASSERT_NE(stage, nullptr);
	EXPECT_EQ(stage->count(), 1);
	EXPECT_EQ(stage->currentData().toInt(), static_cast<int>(ShaderType::COMPUTE));
	auto* code = panel.findChild<CodeEditor*>();
	ASSERT_NE(code, nullptr);
	EXPECT_TRUE(code->isReadOnly());
	EXPECT_EQ(code->getCode(), unit.code);
	EXPECT_EQ(edits, 0);
	auto* compile = panel.findChild<QPushButton*>("shaderCompileButton");
	ASSERT_NE(compile, nullptr);
	EXPECT_FALSE(compile->isEnabled());
	auto* create = panel.findChild<QPushButton*>("shaderCreateButton");
	ASSERT_NE(create, nullptr);
	ASSERT_TRUE(create->isVisible());
	QTest::mouseClick(create, Qt::LeftButton);
	EXPECT_EQ(creates, 1);
}

TEST(ShaderEditorPanelViewTest, SwitchingTargetEndsGestureForOriginalShaderAndDoesNotEmitRefreshEdits)
{
	ShaderEditorPanel panel;
	ShaderUnit original, next;
	original.code = "original";
	next.code = "next";
	UIContext context;
	context.activeShader.target = {4, 0, 12, "fxaa", 20};
	context.activeShader.readOnly = false;
	context.activeShader.stages = {{ShaderType::COMPUTE, &original}};
	panel.Refresh(context);
	const auto originalTarget = context.activeShader.target;
	int edits = 0, endings = 0;
	QObject::connect(&panel, &ShaderEditorPanel::codeEdited, [&](const auto& request) {
		EXPECT_EQ(request.target, originalTarget);
		++edits;
	});
	QObject::connect(&panel, &ShaderEditorPanel::editEnd, [&](const auto& request) {
		EXPECT_EQ(request.target, originalTarget);
		EXPECT_EQ(request.stage, ShaderType::COMPUTE);
		++endings;
	});
	auto* code = panel.findChild<CodeEditor*>();
	ASSERT_NE(code, nullptr);
	code->setPlainText("draft");
	EXPECT_EQ(edits, 1);
	context.activeShader.target = {4, 33, 0, {}, 34};
	context.activeShader.stages = {{ShaderType::VERTEX, &next}};
	panel.Refresh(context);
	EXPECT_EQ(endings, 1);
	EXPECT_EQ(edits, 1);
	EXPECT_EQ(code->getCode(), "next");
	panel.Refresh(context);
	EXPECT_EQ(endings, 1);
	EXPECT_EQ(edits, 1);
}

TEST(ShaderEditorPanelViewTest, GraphShaderCreateDraftSwitchAndExplicitCompileUseRealEditor)
{
	Editor editor(nullptr);
	editor.Initialize();
	editor.NewScene();
	editor.GetEventQueue().Emit(editor::intent::CreateRenderGraph{});
	ShaderEditorPanel panel;
	QObject::connect(&panel, &ShaderEditorPanel::shaderCreateRequested,
	                 [&](const auto& request) { editor.OnUIEvent(request); });
	QObject::connect(&panel, &ShaderEditorPanel::codeEdited,
	                 [&](const auto& request) { editor.OnUIEvent(request); });
	QObject::connect(&panel, &ShaderEditorPanel::compileRequested,
	                 [&](const auto& request) { editor.OnUIEvent(request); });
	QObject::connect(&panel, &ShaderEditorPanel::editBegin,
	                 [&](const auto& request) { editor.OnUIEvent(request); });
	QObject::connect(&panel, &ShaderEditorPanel::editEnd,
	                 [&](const auto& request) { editor.OnUIEvent(request); });
	auto refresh = [&] {
		UIContext context;
		context.activeShader = editor.GetActiveShaderView();
		panel.Refresh(context);
		QApplication::processEvents();
	};
	auto select = [&](const std::string& node) {
		const auto graph = editor.GetRenderGraphView();
		editor.OnUIEvent(editor::intent::SelectGraphDocumentNode{
			{graph.projectEpoch, graph.graph->GetObjectID(), graph.revision}, node});
		editor.Edit();
		refresh();
		editor.Edit(); // Finish the old panel gesture queued during target refresh.
	};
	select("compose");
	panel.resize(700, 500);
	panel.show();
	panel.findChild<QStackedWidget*>()->setCurrentIndex(0);
	QApplication::processEvents();
	auto* code = panel.findChild<CodeEditor*>();
	auto* stages = panel.findChild<QComboBox*>("shaderStageCombo");
	auto* create = panel.findChild<QPushButton*>("shaderCreateButton");
	auto* compile = panel.findChild<QPushButton*>("shaderCompileButton");
	auto* diagnostics = panel.findChild<QLabel*>("shaderDiagnostics");
	ASSERT_NE(code, nullptr);
	ASSERT_NE(stages, nullptr);
	ASSERT_NE(create, nullptr);
	ASSERT_NE(compile, nullptr);
	ASSERT_NE(diagnostics, nullptr);
	ASSERT_TRUE(create->isVisible());
	EXPECT_TRUE(code->isReadOnly());
	EXPECT_EQ(stages->currentData().toInt(), static_cast<int>(ShaderType::COMPUTE));
	const auto originalCode = code->getCode();
	QTest::mouseClick(create, Qt::LeftButton);
	editor.Edit();
	refresh();
	EXPECT_FALSE(code->isReadOnly());
	EXPECT_FALSE(create->isVisible());
	const auto target = editor.GetActiveShaderView().target;
	auto shader = editor.GetResourceManager().Get<ShaderData>(target.shaderUid);
	ASSERT_TRUE(shader);
	const auto originalSpv = shader->GetStage(ShaderType::COMPUTE).spv;
	code->setPlainText("#version 450\nvoid main() { invalid; }");
	editor.Edit();
	EXPECT_EQ(shader->GetStage(ShaderType::COMPUTE).spv, originalSpv);
	select("geometry");
	EXPECT_EQ(stages->count(), 2);
	select("compose");
	EXPECT_EQ(code->getCode(), "#version 450\nvoid main() { invalid; }");
	QTest::mouseClick(compile, Qt::LeftButton);
	editor.Edit();
	refresh();
	EXPECT_TRUE(diagnostics->isVisible());
	EXPECT_FALSE(diagnostics->text().isEmpty());
	EXPECT_EQ(shader->GetStage(ShaderType::COMPUTE).spv, originalSpv);
	EXPECT_EQ(shader->GetStage(ShaderType::COMPUTE).code, "#version 450\nvoid main() { invalid; }");
	std::string tinted = originalCode;
	// Tint the final color read, not the earlier emission accumulation assignment.
	const auto position = tinted.rfind("hdrSample.rgb");
	ASSERT_NE(position, std::string::npos);
	tinted.replace(position, std::string("hdrSample.rgb").size(), "hdrSample.rgb * vec3(1.0, 0.25, 0.25)");
	code->setPlainText(QString::fromStdString(tinted));
	editor.Edit();
	QTest::mouseClick(compile, Qt::LeftButton);
	editor.Edit();
	refresh();
	EXPECT_FALSE(diagnostics->isVisible()) << diagnostics->text().toStdString();
	EXPECT_NE(shader->GetStage(ShaderType::COMPUTE).spv, originalSpv);
}

TEST(ShaderEditorPanelViewTest, TypingAfterGlobalUndoStartsANewCoalescedGesture)
{
	Editor editor(nullptr);
	editor.Initialize();
	editor.NewScene();
	editor.GetEventQueue().Emit(editor::intent::CreateRenderGraph{});
	const auto graph = editor.GetRenderGraphView();
	editor.OnUIEvent(editor::intent::SelectGraphDocumentNode{
		{graph.projectEpoch, graph.graph->GetObjectID(), graph.revision}, "compose"});
	editor.Edit();
	editor.OnUIEvent(editor::intent::CreateEditorShader{editor.GetActiveShaderView().target});
	editor.Edit();
	ShaderEditorPanel panel;
	QObject::connect(&panel, &ShaderEditorPanel::codeEdited,
	                 [&](const auto& request) { editor.OnUIEvent(request); });
	QObject::connect(&panel, &ShaderEditorPanel::editBegin,
	                 [&](const auto& request) { editor.OnUIEvent(request); });
	QObject::connect(&panel, &ShaderEditorPanel::editEnd,
	                 [&](const auto& request) { editor.OnUIEvent(request); });
	auto refresh = [&] {
		UIContext context;
		context.activeShader = editor.GetActiveShaderView();
		panel.Refresh(context);
	};
	refresh();
	panel.show();
	panel.findChild<QStackedWidget*>()->setCurrentIndex(0);
	auto* code = panel.findChild<CodeEditor*>();
	ASSERT_NE(code, nullptr);
	code->setFocus();
	QApplication::processEvents();
	const auto baseline = editor.GetHistory().undo.size();
	const auto original = code->getCode();
	code->setPlainText("first draft");
	editor.Edit();
	refresh();
	EXPECT_EQ(editor.GetHistory().undo.size(), baseline);
	editor.OnUIEvent(editor::intent::Undo{});
	editor.Edit();
	refresh();
	EXPECT_EQ(code->getCode(), original);
	EXPECT_EQ(editor.GetHistory().undo.size(), baseline);
	code->setPlainText("second draft");
	editor.Edit();
	refresh();
	code->setPlainText("second draft with more typing");
	editor.Edit();
	refresh();
	EXPECT_EQ(editor.GetHistory().undo.size(), baseline);
	QFocusEvent focusOut(QEvent::FocusOut);
	QApplication::sendEvent(code, &focusOut);
	editor.Edit();
	EXPECT_EQ(editor.GetHistory().undo.size(), baseline + 1);
	editor.OnUIEvent(editor::intent::Undo{});
	editor.Edit();
	refresh();
	EXPECT_EQ(code->getCode(), original);
}
