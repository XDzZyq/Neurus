/**
 * @file test_shader_editor_panel.cpp
 * @brief Offscreen integration test: real ShaderEditorPanel + ShaderController
 *        + OperationManager through the user's undo/redo scenarios.
 *
 * Unlike the controller-only tests, these instantiate the ACTUAL
 * ShaderEditorPanel and drive it through the same event path the app uses
 * (panel Qt signal -> EventQueue -> ShaderController -> op record -> Undo ->
 * version bump -> panel Refresh repopulates the tree). The "+" buttons are
 * clicked programmatically via the tree's index widgets, and field edits go
 * through ShaderStructModel::setData exactly as the delegate delivers them.
 *
 * Scenarios covered (matching the reported bug):
 *   - Add fields to two different sections, undo both, panel reflects both.
 *   - Add member fields to two different struct definitions, undo both.
 *   - Rename a field via the tree model, undo, panel reflects the old name.
 */

#include <gtest/gtest.h>

#include <QAbstractItemModel>
#include <QApplication>
#include <QTest>
#include <QTreeView>
#include <QComboBox>
#include <QPushButton>
#include <QStackedWidget>
#include <QLabel>
#include <QFocusEvent>
#include "editor/Editor.hpp"
#include "editor/events/GraphEvents.hpp"
#include "editor/events/OperationEvents.hpp"
#include "asset/data/RenderGraphData.hpp"
#include "ui/items/CodeEditor.hpp"

#include "editor/controllers/ShaderController.hpp"
#include "editor/events/EventBus.hpp"
#include "editor/events/ShaderEvents.hpp"
#include "editor/operations/OperationManager.hpp"
#include "asset/ResourceManager.hpp"
#include "core/RenderConfig.hpp"
#include "shader/RenderShader.hpp"
#include "asset/data/ShaderData.hpp"
#include "asset/data/shader/ShaderUnit.hpp"
#include "scene/Mesh.hpp"
#include "scene/Scene.hpp"
#include "ui/UIContext.hpp"
#include "ui/models/ShaderStructModel.hpp"
#include "ui/panels/ShaderEditorPanel.hpp"

using namespace neurus;

namespace {

/** @brief Seeds a realistic vertex IR (one attribute, one uniform, two structs). */
void SeedRealisticIR(ShaderStruct& parsed)
{
	parsed.AB_list.push_back(
		S_IO{ 0, "aPosition", ParaType::VEC3, "vec3", Interp::Smooth });

	parsed.pass_list.push_back(
		S_IO{ 0, "fragColor", ParaType::VEC4, "vec4", Interp::Smooth });

	parsed.uniform_list.push_back(
		S_Uniform{ "uTime", ParaType::FLOAT, 1, 0, "", "float", "" });

	parsed.struct_def_list.push_back(
		S_StructDef{ 0, "LightData", {
			S_IO{ 0, "position", ParaType::VEC3, "vec3", Interp::Smooth },
			S_IO{ 1, "color",    ParaType::VEC3, "vec3", Interp::Smooth },
		}, "lights" });

	parsed.struct_def_list.push_back(
		S_StructDef{ 1, "Material", {
			S_IO{ 0, "albedo",    ParaType::VEC3, "vec3", Interp::Smooth },
			S_IO{ 1, "roughness", ParaType::FLOAT, "float", Interp::Smooth },
		}, "mat" });
}

/** @brief Locates a top-level section row by its display title. */
QModelIndex SectionRow(QAbstractItemModel* model, const QString& title)
{
	for (int row = 0; row < model->rowCount(QModelIndex()); ++row)
	{
		QModelIndex idx = model->index(row, 0, QModelIndex());
		if (idx.data(Qt::DisplayRole).toString() == title)
			return idx;
	}
	return QModelIndex();
}

/**
 * @brief Left-clicks the "+" glyph of a section / struct-def row.
 *
 * The "+" is painted at the right edge of the spanned row by the item
 * delegate (no index widgets); a real mouse click at the glyph's center
 * drives the same editorEvent path the app uses.
 */
void ClickAddCell(QTreeView* tree, const QModelIndex& idx)
{
	tree->scrollTo(idx);
	const QRect r = tree->visualRect(idx);
	ASSERT_FALSE(r.isEmpty()) << "no visual rect for row " << idx.row();
	// The "+" glyph is a 14px button inset 4px from the row's right edge.
	const QPoint glyph(r.right() - 11, r.center().y());
	QTest::mouseClick(tree->viewport(), Qt::LeftButton, Qt::NoModifier, glyph);
}

} // anonymous namespace

// ---------------------------------------------------------------------------
// Fixture
// ---------------------------------------------------------------------------

class ShaderEditorPanelTest : public ::testing::Test
{
protected:
	void SetUp() override
	{
		m_controller.Init(m_ctx);

		m_mesh = m_resources.Load<Mesh>();
		auto shader = m_resources.Load<RenderShader>("TestShader", "v.vert.glsl", "f.frag.glsl");
		shader->GetStage(ShaderType::VERTEX).code = "VERT_V0";
		shader->GetStage(ShaderType::FRAGMENT).code = "FRAG_V0";
		SeedRealisticIR(shader->GetStage(ShaderType::VERTEX).parsed);
		m_mesh->o_shader = shader;
		m_scene.UseMesh(m_mesh);
		m_scene.selections.Select(m_mesh.get(), /*increment=*/false);

		m_uiContext.scene = &m_scene;
		m_uiContext.activeShader.target.projectEpoch = 1;
		m_uiContext.activeShader.target.objectUid = m_mesh->GetObjectID();
		m_uiContext.activeShader.target.shaderUid = shader->GetObjectID();
		m_uiContext.activeShader.readOnly = false;
		m_uiContext.activeShader.stages = {
			{ShaderType::VERTEX, &shader->GetStage(ShaderType::VERTEX)},
			{ShaderType::FRAGMENT, &shader->GetStage(ShaderType::FRAGMENT)}};

		// This controller-only fixture translates the UI intent; real Editor tests
		// below also exercise owner validation before dispatch.
		QObject::connect(&m_panel, &ShaderEditorPanel::fieldAdded,
		                 [this](const editor::intent::AddEditorShaderField& e) {
				m_bus.Enqueue(editor::event::ShaderFieldAddRequested{e.target.shaderUid, e.stage, e.section, e.subFieldIndex});
			});
		QObject::connect(&m_panel, &ShaderEditorPanel::structEdited,
		                 [this](const editor::intent::SetEditorShaderField& e) {
				m_bus.Enqueue(editor::event::ShaderFieldSetRequested{e.target.shaderUid, e.stage, e.section,
					e.fieldIndex, e.subFieldIndex, e.field, e.value});
			});

		// Show the panel so the tree lays out and visualRect works for the
		// delegate-cell clicks used by these tests.
		m_panel.show();
		QApplication::processEvents();
	}

	/** @brief Drains queued events (one "frame" of Editor::Edit()). */
	void Process() { m_bus.Process(); }

	/** @brief One frame of UIManager::Refresh() — repopulates the tree. */
	void RefreshPanel() { m_panel.Refresh(m_uiContext); }

	/** @brief The editable vertex draft for assertions. */
	ShaderUnit& VertexUnit() { return m_mesh->o_shader->GetStage(ShaderType::VERTEX); }

	EventQueue m_bus;
	Scene m_scene;
	OperationManager m_operations{ m_bus };
	ResourceManager m_resources;
	RenderConfig m_config;
	ControllerContext m_ctx{ m_bus, m_resources, m_operations,
	                         [this]() { return &m_scene; },
	                         [this]() { return &m_config; } };
	ShaderController m_controller;
	std::shared_ptr<Mesh> m_mesh;
	UIContext m_uiContext;
	ShaderEditorPanel m_panel;
};

// ---------------------------------------------------------------------------
// Scenarios
// ---------------------------------------------------------------------------

TEST_F(ShaderEditorPanelTest, FieldAdd_TwoDifferentSections_UndoRefreshesTree)
{
	RefreshPanel();

	auto* tree = m_panel.findChild<QTreeView*>();
	ASSERT_NE(tree, nullptr);
	auto* model = static_cast<ShaderStructModel*>(tree->model());
	ASSERT_NE(model, nullptr);

	// Add one field to Attributes, then one to Uniforms (different sections).
	QModelIndex attrs = SectionRow(model, "Attributes");
	ASSERT_TRUE(attrs.isValid());
	ClickAddCell(tree, attrs);
	Process();
	RefreshPanel();

	QModelIndex unifs = SectionRow(model, "Uniforms");
	ASSERT_TRUE(unifs.isValid());
	ClickAddCell(tree, unifs);
	Process();
	RefreshPanel();

	ASSERT_EQ(VertexUnit().parsed.AB_list.size(), 2u);
	ASSERT_EQ(VertexUnit().parsed.uniform_list.size(), 2u);

	// Undo the uniform add — tree must show the attribute add still applied.
	m_operations.Undo();
	RefreshPanel();
	EXPECT_EQ(model->rowCount(SectionRow(model, "Uniforms")), 1);
	EXPECT_EQ(model->rowCount(SectionRow(model, "Attributes")), 2);

	// Undo the attribute add — tree back to the seeded state.
	m_operations.Undo();
	RefreshPanel();
	EXPECT_EQ(model->rowCount(SectionRow(model, "Attributes")), 1);
	EXPECT_FALSE(m_operations.CanUndo());
}

TEST_F(ShaderEditorPanelTest, AddClick_DoesNotMoveFocusAway)
{
	// Clicking "+" must not move keyboard focus anywhere (NoFocus buttons) —
	// dead focus after the tree rebuild was the reported input-loss bug.
	RefreshPanel();

	auto* tree = m_panel.findChild<QTreeView*>();
	ASSERT_NE(tree, nullptr);
	auto* model = static_cast<ShaderStructModel*>(tree->model());
	ASSERT_NE(model, nullptr);

	for (int row = 0; row < model->rowCount(QModelIndex()); ++row)
	{
		QModelIndex sectionIdx = model->index(row, 0, QModelIndex());
		EXPECT_EQ(tree->indexWidget(sectionIdx), nullptr)
			<< "section rows must not use index widgets";
		for (int child = 0; child < model->rowCount(sectionIdx); ++child)
		{
			QModelIndex childIdx = model->index(child, 0, sectionIdx);
			EXPECT_EQ(tree->indexWidget(childIdx), nullptr)
				<< "struct-def rows must not use index widgets";
		}
	}

	// Make the panel a real (offscreen) window so the focus system works.
	m_panel.show();
	QApplication::processEvents();
	m_panel.activateWindow();
	QApplication::processEvents();
	tree->setFocus();
	QApplication::processEvents();

	QWidget* before = QApplication::focusWidget();
	EXPECT_EQ(before, tree) << "tree should own focus before the click";

	ClickAddCell(tree, SectionRow(model, "Attributes"));

	// Focus must still be on the tree — the "+" button must not grab it.
	QWidget* afterClick = QApplication::focusWidget();
	EXPECT_EQ(afterClick, tree)
		<< "focus moved to " << (afterClick ? afterClick->metaObject()->className() : "null")
		<< " after clicking +";

	// After the frame that applies the add + rebuilds the model, focus must be
	// back on the tree (the rebuild drops it; we restore it so window shortcuts
	// keep working — otherwise macOS accessibility swallows key input).
	Process();
	RefreshPanel();
	QWidget* afterRebuild = QApplication::focusWidget();
	EXPECT_EQ(afterRebuild, tree)
		<< "focus must return to the tree after the rebuild (was "
		<< (afterRebuild ? afterRebuild->metaObject()->className() : "null") << ")";
}

TEST_F(ShaderEditorPanelTest, FieldAdd_60FpsFramePattern_UndoRefreshesTree)
{
	// Faithful app frame pattern: the panel refreshes EVERY frame (early-
	// returning when the version cache matches), clicks land between frames,
	// and Process() precedes Refresh() within a frame. Two adds to different
	// sections, then two undos — the tree must track the IR at every step.
	RefreshPanel();

	auto* tree = m_panel.findChild<QTreeView*>();
	ASSERT_NE(tree, nullptr);
	auto* model = static_cast<ShaderStructModel*>(tree->model());
	ASSERT_NE(model, nullptr);

	// Click "+" on Attributes (deferred: applied next frame).
	ClickAddCell(tree, SectionRow(model, "Attributes"));
	RefreshPanel(); // frame N: nothing processed yet — repopulate is a no-op visually
	Process();
	RefreshPanel(); // frame N+1: add applied + repopulated

	// Click "+" on Pass Outputs.
	ClickAddCell(tree, SectionRow(model, "Pass Outputs"));
	RefreshPanel();
	Process();
	RefreshPanel();

	ASSERT_EQ(VertexUnit().parsed.AB_list.size(), 2u);
	ASSERT_EQ(VertexUnit().parsed.pass_list.size(), 2u);

	// Two undos, one per frame, exactly as Ctrl+Z delivers them.
	m_operations.Undo();
	RefreshPanel();
	EXPECT_EQ(model->rowCount(SectionRow(model, "Pass Outputs")), 1);
	EXPECT_EQ(model->rowCount(SectionRow(model, "Attributes")), 2);

	m_operations.Undo();
	RefreshPanel();
	EXPECT_EQ(model->rowCount(SectionRow(model, "Attributes")), 1);
	EXPECT_FALSE(m_operations.CanUndo());

	// Redo restores both in order.
	m_operations.Redo();
	RefreshPanel();
	m_operations.Redo();
	RefreshPanel();
	EXPECT_EQ(VertexUnit().parsed.AB_list.size(), 2u);
	EXPECT_EQ(VertexUnit().parsed.pass_list.size(), 2u);
}

TEST_F(ShaderEditorPanelTest, FieldAdd_TwoStructDefs_UndoRefreshesTree)
{
	RefreshPanel();

	auto* tree = m_panel.findChild<QTreeView*>();
	ASSERT_NE(tree, nullptr);
	auto* model = static_cast<ShaderStructModel*>(tree->model());
	ASSERT_NE(model, nullptr);

	// Add a member field to struct 0, then one to struct 1.
	QModelIndex sd = SectionRow(model, "Struct Definitions");
	ASSERT_TRUE(sd.isValid());
	ClickAddCell(tree, model->index(0, 0, sd));
	Process();
	RefreshPanel();

	sd = SectionRow(model, "Struct Definitions");
	ASSERT_TRUE(sd.isValid());
	ClickAddCell(tree, model->index(1, 0, sd));
	Process();
	RefreshPanel();

	ASSERT_EQ(VertexUnit().parsed.struct_def_list[0].fields.size(), 3u);
	ASSERT_EQ(VertexUnit().parsed.struct_def_list[1].fields.size(), 3u);

	// Undo the struct-1 member add, then the struct-0 one.
	m_operations.Undo();
	RefreshPanel();
	EXPECT_EQ(VertexUnit().parsed.struct_def_list[1].fields.size(), 2u);
	sd = SectionRow(model, "Struct Definitions");
	EXPECT_EQ(model->rowCount(model->index(1, 0, sd)), 2);

	m_operations.Undo();
	RefreshPanel();
	EXPECT_EQ(VertexUnit().parsed.struct_def_list[0].fields.size(), 2u);
	sd = SectionRow(model, "Struct Definitions");
	EXPECT_EQ(model->rowCount(model->index(0, 0, sd)), 2);
	EXPECT_FALSE(m_operations.CanUndo());
}

TEST_F(ShaderEditorPanelTest, StructEdit_RenameViaTree_UndoRefreshesTree)
{
	RefreshPanel();

	auto* tree = m_panel.findChild<QTreeView*>();
	ASSERT_NE(tree, nullptr);
	auto* model = static_cast<ShaderStructModel*>(tree->model());
	ASSERT_NE(model, nullptr);

	// Rename the first attribute via the same setData path the delegate uses.
	QModelIndex attrs = SectionRow(model, "Attributes");
	ASSERT_TRUE(attrs.isValid());
	ASSERT_TRUE(model->setData(model->index(0, 1, attrs), "renamed", Qt::EditRole));
	Process();
	RefreshPanel();

	EXPECT_EQ(VertexUnit().parsed.AB_list[0].name, "renamed");
	attrs = SectionRow(model, "Attributes");
	EXPECT_EQ(model->index(0, 1, attrs).data(Qt::DisplayRole).toString().toStdString(),
	          "renamed");

	// Undo — tree must show the original name again.
	m_operations.Undo();
	RefreshPanel();
	EXPECT_EQ(VertexUnit().parsed.AB_list[0].name, "aPosition");
	attrs = SectionRow(model, "Attributes");
	EXPECT_EQ(model->index(0, 1, attrs).data(Qt::DisplayRole).toString().toStdString(),
	          "aPosition");
	EXPECT_FALSE(m_operations.CanUndo());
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
