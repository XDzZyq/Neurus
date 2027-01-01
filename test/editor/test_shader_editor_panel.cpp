/**
 * @file test_shader_editor_panel.cpp
 * @brief Shader Editor widgets submit semantic edits through Editor history and refresh all modes.
 */
#include <gtest/gtest.h>

#include <QApplication>
#include <QAction>
#include <QButtonGroup>
#include <QTest>
#include <QTreeView>
#include <QListWidget>
#include <QComboBox>
#include <QPushButton>
#include <QStackedWidget>
#include <QToolButton>
#include <QLabel>
#include <QFocusEvent>
#include <QFontMetricsF>
#include <QDialog>
#include <QGraphicsPathItem>
#include <QLineEdit>
#include <QMenu>
#include <QPointer>
#include <QTimer>
#include <QtNodes/BasicGraphicsScene>
#include <QtNodes/internal/NodeGraphicsObject.hpp>

#include "editor/Editor.hpp"
#include "core/Log.hpp"
#include "editor/controllers/GraphEditController.hpp"
#include "editor/events/GraphEvents.hpp"
#include "editor/events/OperationEvents.hpp"
#include "asset/data/RenderGraphData.hpp"
#include "ui/items/CodeEditor.hpp"
#include "ui/items/NodeEditor.hpp"
#include "ui/items/ShaderComputationEditor.hpp"
#include "ui/models/ShaderComputationModel.hpp"
#include "ui/models/ShaderStructModel.hpp"
#include "editor/controllers/ShaderController.hpp"
#include "editor/events/EventBus.hpp"
#include "editor/events/ShaderEvents.hpp"
#include "editor/operations/OperationManager.hpp"
#include "asset/ResourceManager.hpp"
#include "core/RenderConfig.hpp"
#include "shader/RenderShader.hpp"
#include "shader/ShaderParser.hpp"
#include "shader/ShaderLibrary.hpp"
#include "shader/ShaderGraphTranslator.hpp"
#include "asset/data/NeuralManifest.hpp"
#include "asset/data/ShaderData.hpp"
#include "asset/data/shader/ShaderUnit.hpp"
#include "scene/Mesh.hpp"
#include "scene/Scene.hpp"
#include "shader/NeuralShader.hpp"
#include "ui/UIContext.hpp"
#include "ui/panels/ShaderEditorPanel.hpp"
#include "ui/utils/Theme.hpp"

#include <algorithm>
#include <cctype>
#include <stdexcept>
#include <string_view>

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
        vertex.graph = ShaderGraphTranslator::ToGraph(vertex.parsed.ast, ShaderType::VERTEX).graph;
        ASSERT_TRUE(vertex.graph);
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
        QObject::connect(&m_panel, &ShaderEditorPanel::graphEdited, [this](const auto& e) {
            m_bus.Enqueue(editor::event::ShaderGraphEditRequested{e.target.shaderUid, e.stage, e.revision, e.edit});
        });
        QObject::connect(&m_panel, &ShaderEditorPanel::structEdited, [this](const auto& e) {
            m_bus.Enqueue(editor::event::ShaderFieldSetRequested{e.target.shaderUid, e.stage, e.section,
                e.fieldIndex, e.subFieldIndex, e.field, e.value});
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

    const ShaderGraphData::NodeType* Find(ShaderNodeKind kind, const std::string& value)
    {
        if (!VertexUnit().graph) return nullptr;
        for (const auto& node : VertexUnit().graph->nodes)
            if (node->data.kind == kind && (node->data.value == value || node->data.operation == value)) return node.get();
        return nullptr;
    }

    void SelectGraphNode(const std::string& id)
    {
        auto* canvas = m_panel.findChild<NodeEditor*>("shaderComputationCanvas");
        auto& model = dynamic_cast<ShaderComputationModel&>(canvas->Scene().graphModel());
        canvas->nodeSelected(model.FindNode(id));
    }

    EventQueue m_bus;
    Scene m_scene;
    OperationManager m_operations{m_bus};
    ResourceManager m_resources;
    RenderConfig m_config;
    ControllerContext m_ctx{m_bus, m_resources, m_operations,
        [this]() { return &m_scene; }, [this]() { return &m_config; }};
    GraphEditController m_graphEdits{m_ctx};
    ShaderController m_controller;
    std::shared_ptr<Mesh> m_mesh;
    UIContext m_uiContext;
    ShaderEditorPanel m_panel;
};

TEST_F(ShaderEditorPanelTest, StructureAndGraphEditsShareUndoAndRefresh)
{
    auto* tree = m_panel.findChild<QTreeView*>("shaderStructureTree");
    ASSERT_NE(tree, nullptr);
    auto* structure = dynamic_cast<ShaderStructModel*>(tree->model());
    ASSERT_NE(structure, nullptr);
    const auto attributes = structure->index(static_cast<int>(ShaderSection::Attributes), 0);
    ASSERT_EQ(structure->rowCount(attributes), 1);
    EXPECT_EQ(structure->data(structure->index(0, 2, attributes), Qt::DisplayRole).toInt(), 0);
    ASSERT_TRUE(structure->setData(structure->index(0, 1, attributes), "renamed", Qt::EditRole));
    Frame();
    EXPECT_EQ(VertexUnit().parsed.AB_list.front().name, "renamed");
    const auto afterStructure = VertexUnit().code;

    auto* modes = m_panel.findChild<QButtonGroup*>("shaderModeButtons");
    ASSERT_NE(modes, nullptr);
    ASSERT_EQ(modes->buttons().size(), 3);
    modes->button(2)->click();
    const auto* value = Find(ShaderNodeKind::Constant, "0.375");
    ASSERT_NE(value, nullptr);
    const auto id = value->data.id;
    SelectGraphNode(id);
    auto* parameter = m_panel.findChild<QComboBox*>("shaderGraphParameter");
    auto* field = m_panel.findChild<QComboBox*>("shaderGraphParameterValue");
    auto* apply = m_panel.findChild<QPushButton*>("shaderGraphApplyButton");
    ASSERT_NE(parameter, nullptr);
    ASSERT_NE(field, nullptr);
    ASSERT_NE(apply, nullptr);
    parameter->setCurrentIndex(parameter->findData("value"));
    EXPECT_EQ(field->currentText(), "0.375");
    field->setCurrentText("0.25");
    ASSERT_TRUE(apply->isEnabled());
    apply->click();
    Frame();
    ASSERT_NE(Find(ShaderNodeKind::Constant, "0.25"), nullptr);
    EXPECT_EQ(VertexUnit().graph->Find(id)->data.value, "0.25");
    EXPECT_TRUE(VertexUnit().spv.empty());
    m_operations.Undo();
    RefreshPanel();
    EXPECT_EQ(VertexUnit().code, afterStructure);
    EXPECT_EQ(field->currentText(), "0.375");
    m_operations.Undo();
    RefreshPanel();
    EXPECT_EQ(VertexUnit().parsed.AB_list.front().name, "aPosition");
    EXPECT_FALSE(m_operations.CanUndo());
    m_operations.Redo();
    RefreshPanel();
    EXPECT_EQ(VertexUnit().parsed.AB_list.front().name, "renamed");
}

TEST_F(ShaderEditorPanelTest, InlineDefaultEditDefersCodeGenerationAndUndoes)
{
	auto* modes = m_panel.findChild<QButtonGroup*>("shaderModeButtons");
	ASSERT_NE(modes, nullptr);
	modes->button(2)->click();
	auto* functions = m_panel.findChild<QComboBox*>("shaderGraphFunctionCombo");
	ASSERT_NE(functions, nullptr);
	const auto helper = std::ranges::find_if(VertexUnit().graph->functions,
		[](const auto& function) { return function.name == "helper"; });
	ASSERT_NE(helper, VertexUnit().graph->functions.end());
	ASSERT_TRUE(helper->editable);
	const int index = functions->findData(QString::fromStdString(helper->id));
	ASSERT_GE(index, 0);
	functions->setCurrentIndex(index);
	auto* canvas = m_panel.findChild<NodeEditor*>("shaderComputationCanvas");
	ASSERT_NE(canvas, nullptr);
	auto& model = dynamic_cast<ShaderComputationModel&>(canvas->Scene().graphModel());
	const ShaderGraphData::NodeType* output = nullptr;
	for (const auto& node : VertexUnit().graph->nodes)
		if (node->data.function == helper->id && node->data.kind == ShaderNodeKind::Output)
			output = node.get();
	ASSERT_NE(output, nullptr);
	ASSERT_EQ(output->inputs.size(), 1u);
	ASSERT_EQ(output->inputs.front()->data.defaultValue, "0.875");
	const auto outputId = output->data.id;
	const auto id = model.FindNode(outputId);
	ASSERT_NE(id, QtNodes::InvalidNodeId);
	const auto before = VertexUnit().code;
	canvas->inlineDefaultRequested(id, 0, "0.5");
	Frame();
	EXPECT_EQ(VertexUnit().code, before);
	EXPECT_TRUE(VertexUnit().compileDirty);
	EXPECT_EQ(VertexUnit().graph->Find(outputId)->inputs.front()->data.defaultValue, "0.5");
	m_operations.Undo();
	RefreshPanel();
	EXPECT_EQ(VertexUnit().code, before);
	EXPECT_EQ(VertexUnit().graph->Find(outputId)->inputs.front()->data.defaultValue, "0.875");
}

TEST_F(ShaderEditorPanelTest, HeaderButtonsSwitchModesAndStages)
{
	ShaderUnit fragment;
	fragment.code = "#version 450\nvoid main() {}";
	fragment.parsed = ShaderParser::ParseShaderCode(fragment.code, ShaderType::FRAGMENT);
	m_uiContext.activeShader.stages.push_back({ShaderType::FRAGMENT, &fragment});
	RefreshPanel();
	QApplication::processEvents();
	auto* modes = m_panel.findChild<QButtonGroup*>("shaderModeButtons");
	auto* stages = m_panel.findChild<QButtonGroup*>("shaderStageButtons");
	auto* compile = m_panel.findChild<QPushButton*>("shaderCompileButton");
	auto* save = m_panel.findChild<QPushButton*>("shaderSaveButton");
	ASSERT_NE(modes, nullptr);
	ASSERT_NE(stages, nullptr);
	ASSERT_NE(compile, nullptr);
	ASSERT_NE(save, nullptr);
	EXPECT_EQ(modes->checkedId(), 2);
	EXPECT_EQ(stages->checkedId(), static_cast<int>(ShaderType::VERTEX));
	EXPECT_FALSE(modes->button(0)->icon().isNull());
	EXPECT_FALSE(stages->button(0)->icon().isNull());
	const auto center = [this](const QWidget* widget) {
		return widget->mapTo(&m_panel, widget->rect().center());
	};
	EXPECT_NEAR(center(modes->button(0)).y(), center(compile).y(), 1);
	EXPECT_NEAR(center(compile).y(), center(stages->button(0)).y(), 1);
	EXPECT_LT(center(modes->button(0)).x(), center(modes->button(2)).x());
	EXPECT_LT(center(modes->button(2)).x(), center(modes->button(1)).x());
	EXPECT_LT(center(modes->button(1)).x(), center(compile).x());
	EXPECT_LT(center(save).x(), center(stages->button(0)).x());
	const auto actionCenter = [&] {
		const auto left = compile->mapTo(&m_panel, QPoint{}).x();
		const auto right = save->mapTo(&m_panel, save->rect().topRight()).x();
		return (left + right) / 2.0;
	};
	EXPECT_NEAR(actionCenter(), m_panel.width() / 2.0, 1);
	m_uiContext.activeShader.target = {};
	m_uiContext.activeShader.stages.clear();
	RefreshPanel();
	QApplication::processEvents();
	EXPECT_FALSE(modes->button(0)->isEnabled());
	EXPECT_FALSE(stages->button(0)->isVisible());
	EXPECT_NEAR(actionCenter(), m_panel.width() / 2.0, 1);
	m_uiContext.activeShader.target = {1, m_mesh->GetObjectID(), 0, {}, m_mesh->o_shader->GetObjectID()};
	m_uiContext.activeShader.stages = {{ShaderType::VERTEX, &VertexUnit()}, {ShaderType::FRAGMENT, &fragment}};
	RefreshPanel();
	QApplication::processEvents();
	modes->button(0)->click();
	EXPECT_EQ(m_panel.findChild<QStackedWidget*>()->currentIndex(), 0);
	stages->button(static_cast<int>(ShaderType::FRAGMENT))->click();
	RefreshPanel();
	EXPECT_EQ(stages->checkedId(), static_cast<int>(ShaderType::FRAGMENT));
	EXPECT_EQ(m_panel.findChild<CodeEditor*>()->getCode(), fragment.code);
}

TEST_F(ShaderEditorPanelTest, NeuralPassShowsPythonCodeOnlyAndRoutesEdits)
{
	const auto shaderView = m_uiContext.activeShader;
	m_uiContext.activeShader.target = {2, 0, 77, "neural", 42};
	m_uiContext.activeShader.stages.clear();
	m_uiContext.activeShader.readOnly = false;
	m_uiContext.activeShader.neural = NeuralEditorCodeView{};
	m_uiContext.activeShader.neural->code = "class NeuralPass:\n    pass\n";
	m_uiContext.activeShader.neural->revision = 1;
	RefreshPanel();
	QApplication::processEvents();

	auto* code = m_panel.findChild<CodeEditor*>();
	auto* codeMode = m_panel.findChild<QToolButton*>("shaderCodeModeButton");
	auto* structureMode = m_panel.findChild<QToolButton*>("shaderStructureModeButton");
	auto* graphMode = m_panel.findChild<QToolButton*>("shaderGraphModeButton");
	auto* computeStage = m_panel.findChild<QToolButton*>("shaderComputeStageButton");
	auto* compile = m_panel.findChild<QPushButton*>("shaderCompileButton");
	ASSERT_NE(code, nullptr);
	ASSERT_NE(codeMode, nullptr);
	ASSERT_NE(structureMode, nullptr);
	ASSERT_NE(graphMode, nullptr);
	ASSERT_NE(computeStage, nullptr);
	ASSERT_NE(compile, nullptr);
	EXPECT_EQ(m_panel.findChild<QStackedWidget*>()->currentWidget(), code);
	EXPECT_EQ(code->getCode(), m_uiContext.activeShader.neural->code);
	EXPECT_TRUE(codeMode->isVisible());
	EXPECT_FALSE(structureMode->isVisible());
	EXPECT_FALSE(graphMode->isVisible());
	EXPECT_FALSE(computeStage->isVisible());
	EXPECT_FALSE(compile->isEnabled());

	int edits = 0, compiles = 0;
	QObject::connect(&m_panel, &ShaderEditorPanel::neuralCodeEdited,
		[&](const editor::intent::SetNeuralCode& request) {
			++edits;
			EXPECT_EQ(request.target, m_uiContext.activeShader.target);
			EXPECT_EQ(request.code, "class NeuralPass:\n    def forward(self, pos): return pos\n");
		});
	QObject::connect(&m_panel, &ShaderEditorPanel::neuralCompileRequested,
		[&](const editor::intent::CompileNeuralCode& request) {
			++compiles;
			EXPECT_EQ(request.target, m_uiContext.activeShader.target);
		});
	code->setCode("class NeuralPass:\n    def forward(self, pos): return pos\n");
	EXPECT_EQ(edits, 1);
	m_uiContext.activeShader.neural->code = code->getCode();
	m_uiContext.activeShader.neural->revision = 2;
	m_uiContext.activeShader.neural->compileDirty = true;
	RefreshPanel();
	EXPECT_TRUE(compile->isEnabled());
	compile->click();
	EXPECT_EQ(compiles, 1);

	m_uiContext.activeShader = shaderView;
	RefreshPanel();
	QApplication::processEvents();
	EXPECT_TRUE(structureMode->isVisible());
	EXPECT_TRUE(graphMode->isVisible());
	EXPECT_TRUE(m_panel.findChild<QToolButton*>("shaderVertexStageButton")->isVisible());
	EXPECT_EQ(code->getCode(), VertexUnit().code);
}

TEST_F(ShaderEditorPanelTest, CompileShortcutUsesTheActiveShaderAndRequiresDirtyState)
{
	auto* compile = m_panel.findChild<QPushButton*>("shaderCompileButton");
	auto* mode = m_panel.findChild<QToolButton*>("shaderStructureModeButton");
	auto* code = m_panel.findChild<CodeEditor*>();
	ASSERT_NE(compile, nullptr);
	ASSERT_NE(mode, nullptr);
	ASSERT_NE(code, nullptr);
	m_panel.findChild<QToolButton*>("shaderCodeModeButton")->click();
	QT_IGNORE_DEPRECATIONS(QApplication::setActiveWindow(&m_panel);)
	ASSERT_EQ(QApplication::activeWindow(), &m_panel);
	code->setFocus();
	QApplication::processEvents();

	int requests = 0;
	bool fromStructure = false;
	QObject::connect(&m_panel, &ShaderEditorPanel::compileRequested, compile,
		[&](const editor::intent::CompileEditorShader& request) {
			++requests;
			EXPECT_EQ(request.target, m_uiContext.activeShader.target);
			EXPECT_EQ(request.stage, ShaderType::VERTEX);
			fromStructure = request.fromStructure;
		});
	EXPECT_FALSE(compile->isEnabled());
	QTest::keyClick(code, Qt::Key_R, Qt::ControlModifier);
	EXPECT_EQ(requests, 0);

	VertexUnit().compileDirty = true;
	RefreshPanel();
	EXPECT_TRUE(compile->isEnabled());
	QTest::keyClick(code, Qt::Key_R, Qt::ControlModifier);
	EXPECT_EQ(requests, 1);
	EXPECT_FALSE(fromStructure);

	mode->click();
	compile->click();
	EXPECT_EQ(requests, 2);
	EXPECT_TRUE(fromStructure);

	VertexUnit().compileDirty = false;
	RefreshPanel();
	EXPECT_FALSE(compile->isEnabled());
	compile->click();
	EXPECT_EQ(requests, 2);
}

TEST_F(ShaderEditorPanelTest, GraphCreationRequiresAnExplicitRequest)
{
	auto* create = m_panel.findChild<QPushButton*>("shaderCreateGraphButton");
	auto* canvas = m_panel.findChild<NodeEditor*>("shaderComputationCanvas");
	ASSERT_NE(create, nullptr);
	ASSERT_NE(canvas, nullptr);
	EXPECT_FALSE(create->isVisible());
	EXPECT_TRUE(canvas->isVisible());

	const auto graph = VertexUnit().graph;
	VertexUnit().graph.reset();
	VertexUnit().BumpVersion();
	RefreshPanel();
	QApplication::processEvents();
	EXPECT_TRUE(create->isVisible());
	EXPECT_FALSE(canvas->isVisible());
	EXPECT_EQ(create->mapTo(&m_panel, QPoint{}).x(), UiMetrics::PANEL_MARGIN);
	EXPECT_EQ(create->width(), m_panel.width() - 2 * UiMetrics::PANEL_MARGIN);
	EXPECT_EQ(create->y(), 0);

	int requests = 0;
	QObject::connect(&m_panel, &ShaderEditorPanel::shaderGraphCreateRequested, create,
		[&](const editor::intent::CreateEditorShaderGraph& request) {
			++requests;
			EXPECT_EQ(request.target, m_uiContext.activeShader.target);
		});
	create->click();
	EXPECT_EQ(requests, 1);
	EXPECT_FALSE(VertexUnit().graph);

	VertexUnit().graph = graph;
	VertexUnit().BumpVersion();
	RefreshPanel();
	EXPECT_FALSE(create->isVisible());
	EXPECT_TRUE(canvas->isVisible());
}

TEST_F(ShaderEditorPanelTest, GraphConnectionChangesValueFlowAndHistoryRestoresIt)
{
    const auto* value = Find(ShaderNodeKind::Constant, "0.625");
    const auto* sum = Find(ShaderNodeKind::Math, "Add");
    if (!sum) sum = Find(ShaderNodeKind::Math, "+");
    ASSERT_NE(value, nullptr);
    ASSERT_NE(sum, nullptr);
    const auto sourceId = value->data.id;
    const auto targetId = sum->data.id;
    auto* canvas = m_panel.findChild<NodeEditor*>("shaderComputationCanvas");
    ASSERT_NE(canvas, nullptr);
    auto& model = dynamic_cast<ShaderComputationModel&>(canvas->Scene().graphModel());
    const QtNodes::ConnectionId link{model.FindNode(sourceId), 0, model.FindNode(targetId), 0};
    ASSERT_TRUE(model.connectionPossible(link));
    canvas->connectionRequested(link);
    Frame();
    const auto* changed = VertexUnit().graph->Find(targetId);
    ASSERT_NE(changed, nullptr);
    ASSERT_TRUE(changed->inputs.front()->incoming.from);
    EXPECT_EQ(changed->inputs.front()->incoming.from->owner->data.id, sourceId);
    m_operations.Undo();
    RefreshPanel();
    EXPECT_EQ(VertexUnit().code, kPanelSource);
    EXPECT_NE(VertexUnit().graph->Find(targetId)->inputs.front()->incoming.from->owner->data.id, sourceId);
}

TEST_F(ShaderEditorPanelTest, AddAndRemoveTypedNodesAreSeparateUndoSteps)
{
    auto* add = m_panel.findChild<QPushButton*>("shaderGraphAddButton");
    ASSERT_NE(add, nullptr);
    ASSERT_TRUE(add->isEnabled());
    const auto originalCount = VertexUnit().graph->nodes.size();
    QTimer::singleShot(0, &m_panel, [] {
        auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
        EXPECT_NE(dialog, nullptr);
        if (!dialog) return;
        auto* palette = dialog->findChild<QListWidget*>("shaderNodePalette");
        EXPECT_NE(palette, nullptr);
        if (!palette) { dialog->reject(); return; }
        palette->setCurrentRow(0);
        dialog->accept();
    });
    add->click();
    Frame();
    ASSERT_EQ(VertexUnit().graph->nodes.size(), originalCount + 1);
    const auto id = VertexUnit().graph->nodes.back()->data.id;
    SelectGraphNode(id);
    auto* remove = m_panel.findChild<QPushButton*>("shaderGraphRemoveButton");
    ASSERT_NE(remove, nullptr);
    ASSERT_TRUE(remove->isEnabled());
    remove->click();
    Frame();
    EXPECT_EQ(VertexUnit().graph->Find(id), nullptr);
    m_operations.Undo();
    RefreshPanel();
    EXPECT_NE(VertexUnit().graph->Find(id), nullptr);
    m_operations.Undo();
    RefreshPanel();
    EXPECT_EQ(VertexUnit().graph->nodes.size(), originalCount);
}

TEST_F(ShaderEditorPanelTest, ShiftAAddsVectorMathThroughSharedHistory)
{
	auto* modes = m_panel.findChild<QButtonGroup*>("shaderModeButtons");
	auto* canvas = m_panel.findChild<NodeEditor*>("shaderComputationCanvas");
	ASSERT_NE(modes, nullptr);
	ASSERT_NE(canvas, nullptr);
	modes->button(2)->click();
	QT_IGNORE_DEPRECATIONS(QApplication::setActiveWindow(&m_panel);)
	ASSERT_EQ(QApplication::activeWindow(), &m_panel);
	canvas->viewport()->setFocus();
	QApplication::processEvents();
	const auto originalCount = VertexUnit().graph->nodes.size();
	QTest::keyClick(canvas->viewport(), Qt::Key_A, Qt::ShiftModifier);
	auto* menu = m_panel.findChild<QMenu*>("shaderGraphAddMenu");
	ASSERT_NE(menu, nullptr);
	auto* search = menu->findChild<QLineEdit*>("shaderGraphAddSearch");
	ASSERT_NE(search, nullptr);
	search->setText("Vector Math");
	QAction* choice = nullptr;
	for (auto* action : menu->actions())
		if (action->isVisible() && action->text() == "Vector Math") choice = action;
	ASSERT_NE(choice, nullptr);
	choice->trigger();
	menu->close();
	Frame();
	ASSERT_EQ(VertexUnit().graph->nodes.size(), originalCount + 1);
	EXPECT_EQ(VertexUnit().graph->nodes.back()->data.kind, ShaderNodeKind::VectorMath);
	EXPECT_TRUE(VertexUnit().graph->nodes.back()->data.positioned);
	m_operations.Undo();
	RefreshPanel();
	EXPECT_EQ(VertexUnit().graph->nodes.size(), originalCount);
	modes->button(0)->click();
	auto* code = m_panel.findChild<CodeEditor*>();
	ASSERT_NE(code, nullptr);
	code->setFocus();
	QTest::keyClick(code, Qt::Key_A, Qt::ShiftModifier);
	EXPECT_TRUE(std::ranges::none_of(m_panel.findChildren<QMenu*>("shaderGraphAddMenu"),
		[](const auto* pendingMenu) { return pendingMenu->isVisible(); }));
}

TEST_F(ShaderEditorPanelTest, ShaderAddMenuClosesWhenTargetChanges)
{
	auto* modes = m_panel.findChild<QButtonGroup*>("shaderModeButtons");
	auto* canvas = m_panel.findChild<NodeEditor*>("shaderComputationCanvas");
	ASSERT_NE(modes, nullptr);
	ASSERT_NE(canvas, nullptr);
	modes->button(2)->click();
	QT_IGNORE_DEPRECATIONS(QApplication::setActiveWindow(&m_panel);)
	ASSERT_EQ(QApplication::activeWindow(), &m_panel);
	canvas->viewport()->setFocus();
	QApplication::processEvents();
	QTest::keyClick(canvas->viewport(), Qt::Key_A, Qt::ShiftModifier);
	QPointer<QMenu> menu = m_panel.findChild<QMenu*>("shaderGraphAddMenu");
	ASSERT_FALSE(menu.isNull());
	int edits = 0;
	QObject::connect(&m_panel, &ShaderEditorPanel::graphEdited, [&edits](const auto&) { ++edits; });
	m_uiContext.activeShader.target.shaderUid = 0;
	m_uiContext.activeShader.canCreate = true;
	m_uiContext.activeShader.stages.clear();
	RefreshPanel();
	QApplication::processEvents();
	EXPECT_TRUE(menu.isNull() || !menu->isVisible());
	EXPECT_EQ(edits, 0);
}

TEST_F(ShaderEditorPanelTest, InvalidSourceDisablesGraphEditingAndUndoRestoresIt)
{
    auto* code = m_panel.findChild<CodeEditor*>();
    auto* functions = m_panel.findChild<QComboBox*>("shaderGraphFunctionCombo");
    auto* add = m_panel.findChild<QPushButton*>("shaderGraphAddButton");
    auto* diagnostics = m_panel.findChild<QLabel*>("shaderDiagnostics");
    ASSERT_NE(code, nullptr);
    ASSERT_NE(functions, nullptr);
    ASSERT_NE(add, nullptr);
    ASSERT_NE(diagnostics, nullptr);
    code->setPlainText("#version 450\nvoid main() { float broken = ; }");
    Frame();
	EXPECT_TRUE(VertexUnit().parsed.ast.error.empty());
	EXPECT_TRUE(VertexUnit().parsed.ast.tree.empty());
	EXPECT_EQ(functions->count(), 2);
    EXPECT_FALSE(add->isEnabled());
    EXPECT_FALSE(code->isReadOnly());
	EXPECT_TRUE(diagnostics->text().isEmpty());
	EXPECT_TRUE(VertexUnit().compileDirty);
    m_operations.Undo();
    RefreshPanel();
    EXPECT_EQ(VertexUnit().code, kPanelSource);
    EXPECT_EQ(functions->count(), 2);
	EXPECT_FALSE(add->isEnabled());
	m_bus.Emit(editor::event::ShaderCompileRequested{m_uiContext.activeShader.target.shaderUid, ShaderType::VERTEX, false});
	RefreshPanel();
    EXPECT_TRUE(add->isEnabled());
}

TEST(ShaderEditorPanelViewTest, DefaultTargetStaysBlankUntilShaderCreation)
{
	ShaderEditorPanel panel;
	ShaderUnit unit;
	unit.code = "void main() {}";
	UIContext context;
	context.activeShader.target = {4, 21, 0, {}, 22};
	context.activeShader.stages = {{ShaderType::COMPUTE, &unit}};
	panel.Refresh(context);
	EXPECT_EQ(panel.findChild<CodeEditor*>()->getCode(), unit.code);
	context.activeShader.target.shaderUid = 0;
	context.activeShader.canCreate = true;
	context.activeShader.stages.clear();
	panel.Refresh(context);
	auto* vertex = panel.findChild<QToolButton*>("shaderVertexStageButton");
	auto* fragment = panel.findChild<QToolButton*>("shaderFragmentStageButton");
	ASSERT_NE(vertex, nullptr);
	ASSERT_NE(fragment, nullptr);
	EXPECT_FALSE(vertex->isHidden());
	EXPECT_FALSE(fragment->isHidden());
	EXPECT_FALSE(vertex->isEnabled());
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
	auto* stage = panel.findChild<QToolButton*>("shaderComputeStageButton");
	ASSERT_NE(stage, nullptr);
	EXPECT_FALSE(stage->isHidden());
	EXPECT_TRUE(stage->isChecked());
	EXPECT_FALSE(stage->isEnabled());
	auto* code = panel.findChild<CodeEditor*>();
	ASSERT_NE(code, nullptr);
	EXPECT_TRUE(code->isReadOnly());
	EXPECT_TRUE(code->getCode().empty());
	EXPECT_FALSE(panel.findChild<QStackedWidget*>()->isVisible());
	auto* tree = panel.findChild<QTreeView*>("shaderStructureTree");
	ASSERT_NE(tree, nullptr);
	EXPECT_EQ(tree->model()->rowCount(), 0);
	auto* canvas = panel.findChild<NodeEditor*>("shaderComputationCanvas");
	ASSERT_NE(canvas, nullptr);
	EXPECT_TRUE(canvas->Scene().graphModel().allNodeIds().empty());
	EXPECT_EQ(edits, 0);
	auto* compile = panel.findChild<QPushButton*>("shaderCompileButton");
	ASSERT_NE(compile, nullptr);
	EXPECT_FALSE(compile->isEnabled());
	auto* create = panel.findChild<QPushButton*>("shaderCreateButton");
	ASSERT_NE(create, nullptr);
	ASSERT_TRUE(create->isVisible());
	EXPECT_LT(create->y(), 100);
	EXPECT_GT(create->y(), compile->y());
	EXPECT_EQ(create->width(), compile->parentWidget()->width() - 2 * UiMetrics::PANEL_MARGIN);
	QTest::mouseClick(create, Qt::LeftButton);
	EXPECT_EQ(creates, 1);
}

TEST(ShaderEditorPanelViewTest, FusedParameterPortsAndSwizzlesDisplayActualComputationFlow)
{
	ShaderUnit unit;
	unit.code = R"glsl(#version 450
layout(location = 0) in vec3 normal;
layout(location = 1) in vec2 uv;
layout(location = 0) out vec3 color;
layout(set = 2, binding = 3) uniform Camera { mat4 view; } camera;
layout(push_constant) uniform Parameters { vec4 tint; float power; } pc;
void main() { color = pc.tint.rgb * pc.power + normal * uv.x; }
)glsl";
	unit.parsed = ShaderParser::ParseShaderCode(unit.code, ShaderType::FRAGMENT);
	ASSERT_TRUE(unit.parsed.ast.error.empty()) << unit.parsed.ast.error;
	unit.graph = ShaderGraphTranslator::ToGraph(unit.parsed.ast, ShaderType::FRAGMENT).graph;
	ASSERT_TRUE(unit.graph);
	ASSERT_TRUE(unit.graph->functions.front().editable) << unit.graph->functions.front().diagnostic;
	auto authoredGraph = unit.graph->Clone();
	unit.graph = authoredGraph;
	const ShaderGraphData::NodeType* parameter = nullptr;
	const ShaderGraphData::NodeType* pick = nullptr;
	const ShaderGraphData::NodeType* output = nullptr;
	for (const auto& node : unit.graph->nodes)
	{
		if (node->data.kind == ShaderNodeKind::Input && std::ranges::any_of(node->outputs,
			[](const auto& socket) { return socket->data.semantic.starts_with("pc."); })) parameter = node.get();
		if (node->data.kind == ShaderNodeKind::PickDimension && node->data.member == "rgb") pick = node.get();
		if (node->data.kind == ShaderNodeKind::Output) output = node.get();
	}
	ASSERT_NE(parameter, nullptr);
	ASSERT_NE(pick, nullptr);
	ASSERT_NE(output, nullptr);
	EXPECT_EQ(pick->data.member, "rgb");
	EXPECT_EQ(pick->data.type, "vec3");
	auto& sourceSockets = authoredGraph->Find(parameter->data.id)->outputs;
	ASSERT_GE(sourceSockets.size(), 2u);
	ASSERT_EQ(sourceSockets[0]->data.sourceStorage, "Input");
	ASSERT_EQ(sourceSockets[1]->data.sourceStorage, "Input");
	std::rotate(sourceSockets.begin(), sourceSockets.begin() + 2, sourceSockets.end());
	ShaderEditorPanel panel;
	UIContext context;
	context.activeShader.target = {1, 2, 0, {}, 3};
	context.activeShader.readOnly = false;
	context.activeShader.stages = {{ShaderType::FRAGMENT, &unit}};
	panel.Refresh(context);
	auto* canvas = panel.findChild<NodeEditor*>("shaderComputationCanvas");
	ASSERT_NE(canvas, nullptr);
	auto& model = dynamic_cast<ShaderComputationModel&>(canvas->Scene().graphModel());
	const auto inputId = model.FindNode(parameter->data.id);
	const auto outputId = model.FindNode(output->data.id);
	ASSERT_NE(inputId, QtNodes::InvalidNodeId);
	ASSERT_NE(outputId, QtNodes::InvalidNodeId);
	const auto displayedPorts = model.nodeData(inputId, QtNodes::NodeRole::OutPortCount).toUInt();
	EXPECT_EQ(displayedPorts, parameter->outputs.size() + 1);
	ASSERT_TRUE(model.IsGroupHeaderSocket(inputId, 0));
	EXPECT_EQ(model.SourceGroupCaption(inputId, 0), "Input");
	EXPECT_TRUE(model.portData(inputId, QtNodes::PortType::Out, 0,
		QtNodes::PortRole::Caption).toString().isEmpty());
	const auto pickId = model.FindNode(pick->data.id);
	ASSERT_NE(pickId, QtNodes::InvalidNodeId);
	EXPECT_FALSE(model.connectionPossible({inputId, 0, pickId, 0}));
	EXPECT_TRUE(std::ranges::any_of(parameter->outputs, [](const auto& socket) { return socket->data.semantic == "pc.tint"; }));
	EXPECT_TRUE(std::ranges::any_of(parameter->outputs, [](const auto& socket) { return socket->data.semantic == "pc.power"; }));
	EXPECT_TRUE(std::ranges::any_of(parameter->outputs, [](const auto& socket) {
		return socket->data.semantic == "pc.power" && socket->data.sourceStorage == "Push Constants";
	}));
	EXPECT_TRUE(std::ranges::any_of(parameter->outputs, [](const auto& socket) {
		return socket->data.semantic == "camera.view" && socket->data.sourceStorage == "Uniform Buffer";
	}));
	bool pushCaption = false, bufferCaption = false;
	std::size_t inputCount = 0;
	for (QtNodes::PortIndex port = 1; port < displayedPorts; ++port)
	{
		const auto* socket = model.Socket(inputId, QtNodes::PortType::Out, port);
		const auto caption = model.portData(inputId, QtNodes::PortType::Out, port,
			QtNodes::PortRole::Caption).toString();
		EXPECT_FALSE(caption.contains(" : "));
		if (socket->sourceStorage == "Input")
		{
			++inputCount;
			EXPECT_EQ(model.SourceGroupKey(inputId, port), "Input");
		}
		if (socket->semantic == "pc")
		{
			EXPECT_TRUE(model.IsBlockRootSocket(inputId, port));
			EXPECT_TRUE(caption.isEmpty());
			pushCaption = model.SourceGroupCaption(inputId, port) == "pc";
		}
		if (socket->semantic == "camera")
		{
			EXPECT_TRUE(model.IsBlockRootSocket(inputId, port));
			EXPECT_TRUE(caption.isEmpty());
			bufferCaption = model.SourceGroupCaption(inputId, port) == "camera";
		}
		if (socket->semantic == "pc.power") EXPECT_EQ(caption, "power");
		if (socket->semantic == "camera.view") EXPECT_EQ(caption, "view");
	}
	EXPECT_EQ(inputCount, 2u);
	EXPECT_TRUE(pushCaption);
	EXPECT_TRUE(bufferCaption);
	EXPECT_EQ(model.nodeData(outputId, QtNodes::NodeRole::OutPortCount).toUInt(), 0u);
	EXPECT_LT(model.nodeData(inputId, QtNodes::NodeRole::Position).toPointF().x(),
		model.nodeData(outputId, QtNodes::NodeRole::Position).toPointF().x());
	EXPECT_EQ(panel.findChildren<CodeEditor*>().size(), 1); // Only Code mode edits source text.
	auto* tree = panel.findChild<QTreeView*>("shaderStructureTree");
	ASSERT_NE(tree, nullptr);
	auto* structure = dynamic_cast<ShaderStructModel*>(tree->model());
	const auto buffers = structure->index(static_cast<int>(ShaderSection::UniformBuffers), 0);
	ASSERT_EQ(structure->rowCount(buffers), 1);
	EXPECT_EQ(structure->index(0, 2, buffers).data().toInt(), 3);
	EXPECT_TRUE(structure->index(0, 3, buffers).data().toString().contains("set=2"));
	EXPECT_EQ(structure->rowCount(structure->index(0, 0, buffers)), 1);
}

TEST(ShaderEditorPanelViewTest, InlineSocketSliderSubmitsOneDefaultEdit)
{
	ShaderUnit unit;
	unit.code = R"glsl(#version 450
layout(location=0) in float x;
layout(location=0) out float y;
void main(){y=x+0.25;}
)glsl";
	unit.parsed = ShaderParser::ParseShaderCode(unit.code, ShaderType::FRAGMENT);
	ASSERT_TRUE(unit.parsed.ast.error.empty()) << unit.parsed.ast.error;
	unit.graph = ShaderGraphTranslator::ToGraph(unit.parsed.ast, ShaderType::FRAGMENT).graph;
	ASSERT_TRUE(unit.graph);
	ASSERT_TRUE(unit.graph->functions.front().editable) << unit.graph->functions.front().diagnostic;
	std::string nodeId, socketId;
	for (const auto& node : unit.graph->nodes)
		for (const auto& input : node->inputs)
			if (input->data.defaultValue == "0.25")
			{ nodeId = node->data.id; socketId = input->data.id; }
	ASSERT_FALSE(nodeId.empty());
	ShaderEditorPanel panel;
	UIContext context;
	context.activeShader.target = {1, 2, 0, {}, 3};
	context.activeShader.readOnly = false;
	context.activeShader.stages = {{ShaderType::FRAGMENT, &unit}};
	panel.resize(900, 600);
	panel.show();
	panel.Refresh(context);
	auto* modes = panel.findChild<QButtonGroup*>("shaderModeButtons");
	ASSERT_NE(modes, nullptr);
	modes->button(2)->click();
	auto* canvas = panel.findChild<NodeEditor*>("shaderComputationCanvas");
	ASSERT_NE(canvas, nullptr);
	QApplication::processEvents();
	canvas->FitDocument();
	auto& model = dynamic_cast<ShaderComputationModel&>(canvas->Scene().graphModel());
	const auto id = model.FindNode(nodeId);
	ASSERT_NE(id, QtNodes::InvalidNodeId);
	const auto* node = unit.graph->Find(nodeId);
	ASSERT_NE(node, nullptr);
	QtNodes::PortIndex port = 0;
	while (port < node->inputs.size() && node->inputs[port]->data.id != socketId) ++port;
	ASSERT_LT(port, node->inputs.size());
	ASSERT_NE(model.Socket(id, QtNodes::PortType::In, port), nullptr);
	EXPECT_EQ(model.Socket(id, QtNodes::PortType::In, port)->defaultValue, "0.25");
	EXPECT_EQ(model.Socket(id, QtNodes::PortType::In, port)->type, "float");
	EXPECT_TRUE(model.portData(id, QtNodes::PortType::In, port,
		QtNodes::PortRole::Caption).toString().endsWith("0.250"));
	EXPECT_TRUE(model.connections(id, QtNodes::PortType::In, port).empty());
	ASSERT_TRUE(model.HasInlineSlider(id, port));
	const auto track = model.InlineSliderRect(id, port, canvas->Scene().nodeGeometry(),
		QFontMetricsF(canvas->font()));
	ASSERT_GT(track.width(), 10);
	auto* card = canvas->Scene().nodeGraphicsObject(id);
	ASSERT_NE(card, nullptr);
	const auto from = canvas->mapFromScene(card->mapToScene(track.center()));
	const auto to = canvas->mapFromScene(card->mapToScene(QPointF(track.right() - 2, track.center().y())));
	int edits = 0, moves = 0, connections = 0;
	ShaderGraphEdit submitted;
	QObject::connect(&panel, &ShaderEditorPanel::graphEdited, [&](const auto& request) {
		++edits;
		submitted = request.edit;
	});
	QObject::connect(canvas, &NodeEditor::nodeMoveRequested, [&](auto, auto) { ++moves; });
	QObject::connect(canvas, &NodeEditor::connectionRequested, [&](auto) { ++connections; });
	QTest::mousePress(canvas->viewport(), Qt::LeftButton, {}, from);
	QTest::mouseMove(canvas->viewport(), to);
	EXPECT_NE(model.Socket(id, QtNodes::PortType::In, port)->defaultValue, "0.25");
	EXPECT_EQ(unit.graph->Find(nodeId)->inputs[port]->data.defaultValue, "0.25");
	QTest::mouseRelease(canvas->viewport(), Qt::LeftButton, {}, to);
	EXPECT_EQ(edits, 1);
	EXPECT_EQ(moves, 0);
	EXPECT_EQ(connections, 0);
	EXPECT_EQ(submitted.kind, ShaderGraphEditKind::SetDefault);
	EXPECT_EQ(submitted.node, nodeId);
	EXPECT_EQ(submitted.input, socketId);
	EXPECT_NE(submitted.value, "0.25");
	const auto decimal = submitted.value.find('.');
	ASSERT_NE(decimal, std::string::npos);
	EXPECT_EQ(submitted.value.size() - decimal - 1, 3u);
}

TEST(ShaderEditorPanelViewTest, SiblingLoopZonesKeepFullComputationSeparate)
{
	ShaderUnit unit;
	unit.code = R"glsl(#version 450
layout(local_size_x = 1) in;
void main() {
    int total = 0;
    for (int a = 0; a < 2; ++a) total += a;
    for (int b = 0; b < 2; ++b) total += b;
    for (int c = 0; c < 2; ++c) total += c;
    for (int d = 0; d < 2; ++d) total += d;
}
)glsl";
	unit.parsed = ShaderParser::ParseShaderCode(unit.code, ShaderType::COMPUTE);
	ASSERT_TRUE(unit.parsed.ast.error.empty()) << unit.parsed.ast.error;
	unit.graph = ShaderGraphTranslator::ToGraph(unit.parsed.ast, ShaderType::COMPUTE).graph;
	ASSERT_TRUE(unit.graph);
	ShaderComputationEditor editor;
	editor.resize(1200, 800);
	editor.show();
	editor.SetDocument(unit, {}, ShaderType::COMPUTE, 1, false, true);
	QApplication::processEvents();
	auto* canvas = editor.findChild<NodeEditor*>("shaderComputationCanvas");
	ASSERT_NE(canvas, nullptr);
	auto& model = dynamic_cast<ShaderComputationModel&>(canvas->Scene().graphModel());
	const auto zones = [&] {
		std::vector<QRectF> bounds;
		for (const auto* item : canvas->Scene().items())
			if (const auto* path = qgraphicsitem_cast<const QGraphicsPathItem*>(item);
				path && path->zValue() == -1000)
				bounds.push_back(path->sceneBoundingRect());
		return bounds;
	};
	const auto first = zones();
	ASSERT_EQ(first.size(), 4u);
	for (std::size_t i = 0; i < first.size(); ++i)
		for (std::size_t j = i + 1; j < first.size(); ++j)
			EXPECT_FALSE(first[i].intersects(first[j])) << i << " and " << j;
	for (const auto& loop : unit.graph->loops)
	{
		if (loop.function.find("main(") != 0) continue;
		EXPECT_EQ(loop.parent, "root");
		const auto begin = model.FindNode(loop.beginNode), end = model.FindNode(loop.endNode);
		ASSERT_NE(begin, QtNodes::InvalidNodeId);
		ASSERT_NE(end, QtNodes::InvalidNodeId);
		const auto left = model.nodeData(begin, QtNodes::NodeRole::Position).toPointF();
		const auto right = model.nodeData(end, QtNodes::NodeRole::Position).toPointF();
		EXPECT_LT(left.x(), right.x());
	}
	editor.SetDocument(unit, {}, ShaderType::COMPUTE, 1, false, false);
	QApplication::processEvents();
	EXPECT_EQ(zones(), first);
	ShaderUnit nested;
	nested.code = R"glsl(#version 450
layout(local_size_x = 1) in;
void main() {
    int total = 0;
    for (int i = 0; i < 2; ++i) {
        for (int j = 0; j < 2; ++j) total += i + j;
    }
}
)glsl";
	nested.parsed = ShaderParser::ParseShaderCode(nested.code, ShaderType::COMPUTE);
	ASSERT_TRUE(nested.parsed.ast.error.empty()) << nested.parsed.ast.error;
	nested.graph = ShaderGraphTranslator::ToGraph(nested.parsed.ast, ShaderType::COMPUTE).graph;
	ASSERT_TRUE(nested.graph);
	editor.SetDocument(nested, {}, ShaderType::COMPUTE, 2, false, true);
	QApplication::processEvents();
	auto nestedZones = zones();
	ASSERT_EQ(nestedZones.size(), 2u);
	if (nestedZones[0].width() * nestedZones[0].height()
		< nestedZones[1].width() * nestedZones[1].height()) std::swap(nestedZones[0], nestedZones[1]);
	EXPECT_TRUE(nestedZones[0].contains(nestedZones[1]));
}

TEST(ShaderEditorPanelViewTest, LightingMainDisplaysFiveFunctionCalls)
{
	ShaderUnit unit;
	unit.parsed = ShaderParser::ParseShaderFile("res/shaders/compute/pbr_lighting.comp.glsl", ShaderType::COMPUTE);
	ASSERT_TRUE(unit.parsed.ast.error.empty()) << unit.parsed.ast.error;
	ShaderLibrary::RefreshGraph(unit, ShaderType::COMPUTE);
	ASSERT_TRUE(unit.graph) << unit.graphError;
	ShaderEditorPanel panel;
	UIContext context;
	context.activeShader.target = {1, 0, 0, "LightingPass", 2};
	context.activeShader.stages = {{ShaderType::COMPUTE, &unit}};
	panel.resize(1200, 800);
	panel.show();
	panel.Refresh(context);
	QApplication::processEvents();
	auto* canvas = panel.findChild<NodeEditor*>("shaderComputationCanvas");
	ASSERT_NE(canvas, nullptr);
	auto& model = dynamic_cast<ShaderComputationModel&>(canvas->Scene().graphModel());
	int calls = 0, code = 0;
	std::vector<QRectF> cards;
	for (const auto id : model.allNodeIds())
	{
		const auto* node = model.GraphNode(id);
		if (node->kind == ShaderNodeKind::FunctionCall) ++calls;
		if (node->kind == ShaderNodeKind::Code) ++code;
		const auto position = model.nodeData(id, QtNodes::NodeRole::Position).toPointF();
		const auto size = model.nodeData(id, QtNodes::NodeRole::Size).toSizeF();
		const QRectF card(position, size);
		for (const auto& previous : cards) EXPECT_FALSE(card.intersects(previous));
		cards.push_back(card);
	}
	EXPECT_EQ(calls, 5);
	EXPECT_EQ(code, 0);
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
	QApplication::processEvents();
	auto* code = panel.findChild<CodeEditor*>();
	auto* stages = panel.findChild<QButtonGroup*>("shaderStageButtons");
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
	EXPECT_TRUE(std::ranges::none_of(stages->buttons(), [](const auto* button) { return !button->isHidden(); }));
	EXPECT_FALSE(panel.findChild<QStackedWidget*>()->isVisible());
	EXPECT_TRUE(code->getCode().empty());
	QTest::mouseClick(create, Qt::LeftButton);
	editor.Edit();
	refresh();
	panel.findChild<QToolButton*>("shaderCodeModeButton")->click();
	EXPECT_FALSE(code->isReadOnly());
	EXPECT_FALSE(create->isVisible());
	EXPECT_FALSE(stages->button(static_cast<int>(ShaderType::COMPUTE))->isHidden());
	EXPECT_TRUE(stages->button(static_cast<int>(ShaderType::COMPUTE))->isChecked());
	EXPECT_FALSE(compile->isEnabled());
	const auto originalCode = code->getCode();
	const auto target = editor.GetActiveShaderView().target;
	auto shader = editor.GetResourceManager().Get<ShaderData>(target.shaderUid);
	ASSERT_TRUE(shader);
	const auto originalSpv = shader->GetStage(ShaderType::COMPUTE).spv;
	code->setPlainText("#version 450\nvoid main() { invalid; }");
	editor.Edit();
	EXPECT_EQ(shader->GetStage(ShaderType::COMPUTE).spv, originalSpv);
	select("geometry");
	EXPECT_TRUE(std::ranges::none_of(stages->buttons(), [](const auto* button) { return !button->isHidden(); }));
	EXPECT_TRUE(code->getCode().empty());
	EXPECT_TRUE(create->isVisible());
	select("compose");
	EXPECT_EQ(code->getCode(), "#version 450\nvoid main() { invalid; }");
	ASSERT_TRUE(compile->isEnabled());
	auto& logs = LogBuffer::instance();
	const auto beforeCompile = logs.HeadSeq();
	QTest::mouseClick(compile, Qt::LeftButton);
	editor.Edit();
	refresh();
	EXPECT_TRUE(diagnostics->isVisible());
	EXPECT_FALSE(diagnostics->text().isEmpty());
	EXPECT_TRUE(compile->isEnabled());
	EXPECT_EQ(shader->GetStage(ShaderType::COMPUTE).spv, originalSpv);
	EXPECT_EQ(shader->GetStage(ShaderType::COMPUTE).code, "#version 450\nvoid main() { invalid; }");
	int failures = 0;
	for (auto seq = beforeCompile + 1; seq <= logs.HeadSeq(); ++seq)
	{
		LogEntry entry;
		if (!logs.BySeq(seq, entry)
		    || entry.message.find("[ShaderController] Shader compile failed:") == std::string::npos)
			continue;
		++failures;
		EXPECT_EQ(entry.level, LogLevel::Error);
		EXPECT_NE(entry.message.find("shader=" + std::to_string(target.shaderUid)), std::string::npos);
		EXPECT_NE(entry.message.find("stage=" + ShaderData::TypeToString(ShaderType::COMPUTE)), std::string::npos);
		EXPECT_NE(entry.message.find(shader->GetStage(ShaderType::COMPUTE).compileError), std::string::npos);
	}
	EXPECT_EQ(failures, 1);
	std::string tinted = originalCode;
	// Tint the final color read, not the earlier emission accumulation assignment.
	const auto position = tinted.rfind("hdrSample.rgb");
	ASSERT_NE(position, std::string::npos);
	tinted.replace(position, std::string("hdrSample.rgb").size(), "hdrSample.rgb * vec3(1.0, 0.25, 0.25)");
	code->setPlainText(QString::fromStdString(tinted));
	editor.Edit();
	refresh();
	QTest::mouseClick(compile, Qt::LeftButton);
	editor.Edit();
	refresh();
	EXPECT_FALSE(diagnostics->isVisible()) << diagnostics->text().toStdString();
	EXPECT_FALSE(compile->isEnabled());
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
	panel.findChild<QToolButton*>("shaderCodeModeButton")->click();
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

TEST(ShaderEditorPanelViewTest, NeuralCompileFailureKeepsDraftAndShowsError)
{
	Editor editor(nullptr);
	editor.Initialize();
	editor.NewScene();
	auto& events = editor.GetEventQueue();
	events.Emit(editor::intent::CreateRenderGraph{});
	std::string created, error;
	events.Emit(editor::intent::AddRenderGraphNode{"NeuralPass", "neural", &created, &error});
	ASSERT_TRUE(error.empty()) << error;
	editor.SetNeuralManifestExtractor([](std::string_view) -> NeuralManifest {
		throw std::runtime_error("describe failed: broken pass");
	});
	const auto graph = editor.GetRenderGraphView();
	editor.OnUIEvent(editor::intent::SelectGraphDocumentNode{
		{graph.projectEpoch, graph.graph->GetObjectID(), graph.revision}, "neural"});
	editor.Edit();

	ShaderEditorPanel panel;
	QObject::connect(&panel, &ShaderEditorPanel::neuralCodeEdited,
	                 [&](const auto& request) { editor.OnUIEvent(request); });
	QObject::connect(&panel, &ShaderEditorPanel::neuralCompileRequested,
	                 [&](const auto& request) { editor.OnUIEvent(request); });
	auto refresh = [&] {
		UIContext context;
		context.activeShader = editor.GetActiveShaderView();
		panel.Refresh(context);
		QApplication::processEvents();
	};
	panel.resize(700, 500);
	panel.show();
	refresh();
	auto* code = panel.findChild<CodeEditor*>();
	auto* compile = panel.findChild<QPushButton*>("shaderCompileButton");
	auto* diagnostics = panel.findChild<QLabel*>("shaderDiagnostics");
	ASSERT_NE(code, nullptr);
	ASSERT_NE(compile, nullptr);
	ASSERT_NE(diagnostics, nullptr);
	EXPECT_FALSE(code->isReadOnly());
	EXPECT_FALSE(compile->isEnabled());

	const std::string broken = "class NeuralPass:\n    pass # broken\n";
	code->setPlainText(QString::fromStdString(broken));
	editor.Edit();
	refresh();
	EXPECT_TRUE(compile->isEnabled());
	QTest::mouseClick(compile, Qt::LeftButton);
	editor.Edit();
	refresh();
	EXPECT_TRUE(diagnostics->isVisible());
	EXPECT_NE(diagnostics->text().toStdString().find("describe failed: broken pass"), std::string::npos)
		<< diagnostics->text().toStdString();
	EXPECT_TRUE(compile->isEnabled());
	const auto view = editor.GetActiveShaderView();
	ASSERT_TRUE(view.neural.has_value());
	EXPECT_EQ(view.neural->code, broken);
	EXPECT_TRUE(view.neural->compileDirty);
	EXPECT_NE(view.error.find("describe failed"), std::string::npos);
	const auto* node = editor.GetRenderGraph().FindNode("neural");
	ASSERT_NE(node, nullptr);
	const auto shader = editor.GetResourceManager().Get<NeuralShader>(node->data.Pass()->shader->GetObjectID());
	ASSERT_TRUE(shader);
	EXPECT_TRUE(shader->HasCompiledProgram());
	EXPECT_NE(shader->GetCompiledCode(), broken);
}
