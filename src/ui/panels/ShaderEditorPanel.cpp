#include "ShaderEditorPanel.hpp"

#include "ui/items/CodeEditor.hpp"
#include "ui/items/ShaderStructureEditor.hpp"
#include "ui/items/ShaderComputationEditor.hpp"
#include "ui/UIContext.hpp"
#include "ui/Icons.hpp"
#include "ui/utils/I18n.hpp"
#include "ui/utils/Theme.hpp"
#include "asset/data/shader/ShaderUnit.hpp"

#include <QButtonGroup>
#include <QHBoxLayout>
#include <QLabel>
#include <QPushButton>
#include <QShortcut>
#include <QSizePolicy>
#include <QStackedWidget>
#include <QToolButton>
#include <QVBoxLayout>

#include <algorithm>

namespace neurus {
namespace {
constexpr int kCodeMode = 0;
constexpr int kStructureMode = 1;
constexpr int kGraphMode = 2;
}

ShaderEditorPanel::ShaderEditorPanel(QWidget* parent)
	: UIPanel(kType, "Shader Editor", parent)
{
	auto* root = new QVBoxLayout(this);
	root->setContentsMargins(UiMetrics::PANEL_MARGIN, UiMetrics::PANEL_MARGIN,
	                        UiMetrics::PANEL_MARGIN, UiMetrics::PANEL_MARGIN);
	root->setSpacing(UiMetrics::SPACING);
	auto* toolbar = new QHBoxLayout();
	toolbar->setSpacing(UiMetrics::SPACING);
	const int sideWidth = 4 * 34 + 3 * UiMetrics::SPACING;
	auto* modes = new QWidget(this);
	modes->setMinimumWidth(sideWidth);
	auto* modeLayout = new QHBoxLayout(modes);
	modeLayout->setContentsMargins(0, 0, 0, 0);
	modeLayout->setSpacing(UiMetrics::SPACING);
	m_modeGroup = new QButtonGroup(this);
	m_modeGroup->setObjectName("shaderModeButtons");
	const std::array modeIcons{"shader_editor:code_mode", "shader_editor:struct_mode", "shader_editor:graph_mode"};
	for (int mode : {kCodeMode, kGraphMode, kStructureMode})
	{
		auto* button = new QToolButton(this);
		button->setCheckable(true);
		button->setIcon(Icons::GetIcon(modeIcons[mode]));
		button->setIconSize({20, 20});
		button->setFixedSize(34, 32);
		m_modeGroup->addButton(button, mode);
		m_modeButtons[mode] = button;
		modeLayout->addWidget(button);
	}
	m_modeButtons[kCodeMode]->setObjectName("shaderCodeModeButton");
	m_modeButtons[kStructureMode]->setObjectName("shaderStructureModeButton");
	m_modeButtons[kGraphMode]->setObjectName("shaderGraphModeButton");
	m_modeButtons[kGraphMode]->setChecked(true);
	modeLayout->addStretch();
	toolbar->addWidget(modes, 1);
	m_compileBtn = new QPushButton(this);
	m_compileBtn->setObjectName("shaderCompileButton");
	m_compileBtn->setEnabled(false);
	m_saveBtn = new QPushButton(this);
	m_saveBtn->setObjectName("shaderSaveButton");
	auto* actions = new QHBoxLayout();
	actions->setSpacing(UiMetrics::SPACING);
	actions->addWidget(m_compileBtn);
	actions->addWidget(m_saveBtn);
	toolbar->addLayout(actions);
	auto* stages = new QWidget(this);
	stages->setMinimumWidth(sideWidth);
	auto* stageLayout = new QHBoxLayout(stages);
	stageLayout->setContentsMargins(0, 0, 0, 0);
	stageLayout->setSpacing(UiMetrics::SPACING);
	stageLayout->addStretch();
	m_stageGroup = new QButtonGroup(this);
	m_stageGroup->setObjectName("shaderStageButtons");
	const std::array stageIcons{"shader_editor:vertex_shader", "shader_editor:fragment_shader", "shader_editor:compute_shader"};
	for (int stage = 0; stage < static_cast<int>(m_stageButtons.size()); ++stage)
	{
		auto* button = new QToolButton(this);
		button->setCheckable(true);
		button->setFixedSize(34, 32);
		button->setIconSize({20, 20});
		if (stage < static_cast<int>(stageIcons.size())) button->setIcon(Icons::GetIcon(stageIcons[stage]));
		else button->setText("G");
		button->hide();
		m_stageGroup->addButton(button, stage);
		m_stageButtons[stage] = button;
		stageLayout->addWidget(button);
	}
	m_stageButtons[0]->setObjectName("shaderVertexStageButton");
	m_stageButtons[1]->setObjectName("shaderFragmentStageButton");
	m_stageButtons[2]->setObjectName("shaderComputeStageButton");
	m_stageButtons[3]->setObjectName("shaderGeometryStageButton");
	toolbar->addWidget(stages, 1);
	root->addLayout(toolbar);
	m_createBtn = new QPushButton(this);
	m_createBtn->setObjectName("shaderCreateButton");
	m_createBtn->hide();
	root->addWidget(m_createBtn);
	m_diagnostics = new QLabel(this);
	m_diagnostics->setObjectName("shaderDiagnostics");
	m_diagnostics->setTextFormat(Qt::PlainText);
	m_diagnostics->setWordWrap(true);
	m_diagnostics->hide();
	root->addWidget(m_diagnostics);
	m_emptyLabel = new QLabel(this);
	m_emptyLabel->setAlignment(Qt::AlignCenter);
	m_emptyLabel->setProperty("muted", true);
	root->addWidget(m_emptyLabel);
	m_contentStack = new QStackedWidget(this);
	m_codeEditor = new CodeEditor(this);
	m_codeEditor->setLanguage(CodeEditor::Language::GLSL);
	m_contentStack->addWidget(m_codeEditor);
	m_structureEditor = new ShaderStructureEditor(this);
	m_contentStack->addWidget(m_structureEditor);
	m_graphEditor = new ShaderComputationEditor(this);
	m_contentStack->addWidget(m_graphEditor);
	m_createGraphPage = new QWidget(m_contentStack);
	auto* createGraphLayout = new QVBoxLayout(m_createGraphPage);
	createGraphLayout->setContentsMargins(0, 0, 0, 0);
	createGraphLayout->setSpacing(UiMetrics::SPACING);
	m_createGraphBtn = new QPushButton(m_createGraphPage);
	m_createGraphBtn->setObjectName("shaderCreateGraphButton");
	createGraphLayout->addWidget(m_createGraphBtn);
	createGraphLayout->addStretch();
	m_contentStack->addWidget(m_createGraphPage);
	updateModePage();
	root->addWidget(m_contentStack, 1);
	m_blankSpace = new QWidget(this);
	m_blankSpace->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
	root->addWidget(m_blankSpace, 1);
	m_contentStack->hide();

	connect(m_modeGroup, &QButtonGroup::idClicked, this, [this]() {
		FinishCodeGesture();
		updateModePage();
	});
	connect(m_compileBtn, &QPushButton::clicked, this, [this]() {
		if (m_neural)
		{
			if (!m_readOnly && m_target.graphUid && !m_target.node.empty())
				emit neuralCompileRequested({m_target});
			return;
		}
		if (m_readOnly || !m_target.shaderUid || m_refreshStage) return;
		FinishCodeGesture();
		emit compileRequested({m_target, static_cast<ShaderType>(m_cachedStageType),
			m_modeGroup->checkedId() == kStructureMode});
	});
	auto* compileShortcut = new QShortcut(QKeySequence(Qt::CTRL | Qt::Key_R), this);
	compileShortcut->setContext(Qt::WidgetWithChildrenShortcut);
	compileShortcut->setAutoRepeat(false);
	connect(compileShortcut, &QShortcut::activated, m_compileBtn, &QPushButton::click);
	connect(m_codeEditor, &CodeEditor::codeChanged, this, [this](const std::string& code) {
		if (m_neural)
		{
			if (!m_readOnly && m_target.graphUid && !m_target.node.empty())
				emit neuralCodeEdited({m_target, code});
			return;
		}
		if (m_readOnly || !m_target.shaderUid || m_refreshStage) return;
		BeginCodeGesture();
		emit codeEdited({m_target, static_cast<ShaderType>(m_cachedStageType), code});
	});
	connect(m_codeEditor, &CodeEditor::editingStarted, this, &ShaderEditorPanel::BeginCodeGesture);
	connect(m_codeEditor, &CodeEditor::editingFinished, this, &ShaderEditorPanel::FinishCodeGesture);
	connect(m_graphEditor, &ShaderComputationEditor::editRequested, this, [this](const auto& edit) {
			if (m_readOnly || m_refreshStage || edit.target != m_target
			    || static_cast<int>(edit.stage) != m_cachedStageType) return;
			FinishCodeGesture();
			emit graphEdited(edit);
		});
	connect(m_structureEditor, &ShaderStructureEditor::fieldEdited, this, [this](const auto& edit) {
		if (m_readOnly || m_refreshStage || edit.target != m_target) return;
		FinishCodeGesture();
		emit structEdited(edit);
	});
	connect(m_structureEditor, &ShaderStructureEditor::fieldAdded, this, [this](const auto& edit) {
		if (m_readOnly || m_refreshStage || edit.target != m_target) return;
		FinishCodeGesture();
		emit fieldAdded(edit);
	});
	connect(m_structureEditor, &ShaderStructureEditor::fieldRemoved, this, [this](const auto& edit) {
		if (m_readOnly || m_refreshStage || edit.target != m_target) return;
		FinishCodeGesture();
		emit fieldRemoved(edit);
	});
	connect(m_structureEditor, &ShaderStructureEditor::functionRequested, this, [this](const auto& name) {
		m_modeButtons[kGraphMode]->setChecked(true);
		FinishCodeGesture();
		updateModePage();
		m_graphEditor->SelectFunction(name);
	});
	connect(m_structureEditor, &ShaderStructureEditor::declarationSelected,
		m_graphEditor, &ShaderComputationEditor::SelectDeclaration);
	connect(m_createBtn, &QPushButton::clicked, this, [this]() {
		if (m_target.objectUid || m_target.graphUid) emit shaderCreateRequested({m_target});
	});
	connect(m_createGraphBtn, &QPushButton::clicked, this, [this]() {
		if (m_readOnly || !m_target.shaderUid || m_refreshStage || m_hasGraph) return;
		FinishCodeGesture();
		emit shaderGraphCreateRequested({m_target});
	});
	connect(m_stageGroup, &QButtonGroup::idClicked, this, [this](int stage) {
		FinishCodeGesture();
		m_cachedStageType = stage;
		m_refreshStage = true;
		m_compileBtn->setEnabled(false);
		m_createGraphBtn->setEnabled(false);
		m_codeEditor->setReadOnly(true);
		m_structureEditor->SetReadOnly(true);
		m_graphEditor->SetReadOnly(true);
	});
	setShowEmptyState(true);
	Retranslate();
}

ShaderEditorPanel::~ShaderEditorPanel()
{
	for (auto* child : findChildren<QObject*>()) QObject::disconnect(child, nullptr, this, nullptr);
}

void ShaderEditorPanel::Restyle()
{
	if (m_structureEditor) m_structureEditor->Restyle();
	if (m_graphEditor) m_graphEditor->Restyle();
}

void ShaderEditorPanel::Retranslate()
{
	auto& i18n = I18n::instance();
	const std::array modeNames{i18n.translate("Code"), i18n.translate("Structure"), i18n.translate("Shader Graph")};
	for (size_t mode = 0; mode < m_modeButtons.size(); ++mode)
	{
		m_modeButtons[mode]->setToolTip(modeNames[mode]);
		m_modeButtons[mode]->setAccessibleName(modeNames[mode]);
	}
	const std::array stageNames{QStringLiteral("VERTEX"), QStringLiteral("FRAGMENT"),
		QStringLiteral("COMPUTE"), QStringLiteral("GEOMETRY")};
	for (size_t stage = 0; stage < m_stageButtons.size(); ++stage)
	{
		m_stageButtons[stage]->setToolTip(stageNames[stage]);
		m_stageButtons[stage]->setAccessibleName(stageNames[stage]);
	}
	m_compileBtn->setText(i18n.translate("Compile"));
	m_saveBtn->setText(i18n.translate("Save"));
	m_emptyLabel->setText(i18n.translate("No shader target selected"));
	m_createBtn->setText(i18n.translate("Create Shader"));
	m_createGraphBtn->setText(i18n.translate("Create Shader Graph"));
	m_structureEditor->Retranslate();
	m_graphEditor->Retranslate();
}

void ShaderEditorPanel::BeginCodeGesture()
{
	if (m_codeGesture || m_readOnly || !m_target.shaderUid || m_refreshStage) return;
	m_editTarget = m_target;
	m_editStage = static_cast<ShaderType>(m_cachedStageType);
	m_codeGesture = true;
	emit editBegin({m_editTarget, m_editStage});
}

void ShaderEditorPanel::FinishCodeGesture()
{
	if (!m_codeGesture) return;
	m_codeGesture = false;
	emit editEnd({m_editTarget, m_editStage});
}

void ShaderEditorPanel::Refresh(const UIContext& ctx)
{
	const auto& view = ctx.activeShader;
	const bool neural = view.neural.has_value();
	const bool targetChanged = view.target != m_target || neural != m_neural;
	if (targetChanged) FinishCodeGesture();
	m_target = view.target;
	m_readOnly = view.readOnly;
	if (neural)
	{
		if (!m_neural) m_codeEditor->setLanguage(CodeEditor::Language::Python);
		m_neural = true;
		setShowCreateButton(false);
		setShowEmptyState(false);
		m_modeButtons[kCodeMode]->setChecked(true);
		m_modeButtons[kGraphMode]->hide();
		m_modeButtons[kStructureMode]->hide();
		for (auto* button : m_stageButtons) button->hide();
		m_displayedStages.clear();
		m_hasGraph = false;
		m_createGraphBtn->setEnabled(false);
		m_diagnostics->setText(QString::fromStdString(view.error));
		m_contentStack->show();
		m_blankSpace->hide();
		m_modeButtons[kCodeMode]->setEnabled(true);
		m_compileBtn->setEnabled(!m_readOnly && view.neural->compileDirty);
		m_saveBtn->hide();
		m_codeEditor->setReadOnly(m_readOnly);
		m_structureEditor->SetReadOnly(true);
		m_graphEditor->SetReadOnly(true);
		updateModePage();
		if (targetChanged || !m_neuralCodeLoaded || view.neural->revision != m_cachedNeuralRevision)
		{
			QSignalBlocker block(m_codeEditor);
			m_codeEditor->setCode(view.neural->code);
			m_cachedNeuralRevision = view.neural->revision;
			m_neuralCodeLoaded = true;
		}
		m_cachedShaderVersion = -1;
		m_refreshStage = false;
		return;
	}
	if (m_neural)
	{
		m_neural = false;
		m_neuralCodeLoaded = false;
		m_codeEditor->setLanguage(CodeEditor::Language::GLSL);
		m_modeButtons[kGraphMode]->show();
		m_modeButtons[kStructureMode]->show();
		m_saveBtn->show();
		m_cachedShaderVersion = -1;
	}
	setShowCreateButton(view.canCreate);
	std::vector<ShaderType> availableStages;
	for (const auto& stage : view.stages) availableStages.push_back(stage.stage);
	if (availableStages.empty() && view.canCreate && view.target.objectUid)
		availableStages = {ShaderType::VERTEX, ShaderType::FRAGMENT};
	const bool stagesChanged = availableStages != m_displayedStages;
	if (stagesChanged)
	{
		FinishCodeGesture();
		m_displayedStages.clear();
		for (auto* button : m_stageButtons) button->hide();
		for (const auto stage : availableStages)
		{
			m_stageButtons[static_cast<int>(stage)]->show();
			m_displayedStages.push_back(stage);
		}
		if (!m_displayedStages.empty())
		{
			if (std::ranges::find(m_displayedStages, static_cast<ShaderType>(m_cachedStageType)) == m_displayedStages.end())
				m_cachedStageType = static_cast<int>(m_displayedStages.front());
			m_stageButtons[m_cachedStageType]->setChecked(true);
		}
		else
		{
			m_stageGroup->setExclusive(false);
			for (auto* button : m_stageButtons) button->setChecked(false);
			m_stageGroup->setExclusive(true);
		}
	}
	const ShaderUnit* unit = nullptr;
	if (view.target.shaderUid && !view.canCreate)
		for (const auto& stage : view.stages)
			if (static_cast<int>(stage.stage) == m_cachedStageType) unit = stage.unit;
	std::string error = view.error;
	if (unit && !unit->parsed.ast.error.empty() && error != unit->parsed.ast.error)
	{
		if (!error.empty()) error += '\n';
		error += unit->parsed.ast.error;
	}
	if (unit && !unit->graphError.empty())
	{
		if (!error.empty()) error += '\n';
		error += unit->graphError;
		if (unit->graphAuthored)
			error += '\n' + I18n::instance().translate("The graph draft is incomplete. Code shows the last generated source.").toStdString();
	}
	m_diagnostics->setText(QString::fromStdString(error));
	m_hasGraph = unit && unit->graph;
	m_createGraphBtn->setEnabled(unit && !m_readOnly);
	setShowEmptyState(!unit && !view.canCreate);
	m_contentStack->setVisible(unit != nullptr);
	updateModePage();
	m_blankSpace->setVisible(unit == nullptr);
	for (auto* button : m_stageButtons) button->setEnabled(unit != nullptr);
	for (auto* button : m_modeButtons) button->setEnabled(unit != nullptr);
	m_compileBtn->setEnabled(unit && !m_readOnly && unit->compileDirty);
	m_saveBtn->setEnabled(false);
	m_codeEditor->setReadOnly(!unit || m_readOnly);
	m_structureEditor->SetReadOnly(!unit || m_readOnly);
	m_graphEditor->SetReadOnly(!unit || m_readOnly || unit->parsed.ast.tree.empty());
	if (!unit)
	{
		{
			QSignalBlocker block(m_codeEditor);
			m_codeEditor->setCode("");
		}
		m_structureEditor->ClearDocument();
		m_graphEditor->ClearDocument();
		m_cachedShaderVersion = -1;
		m_refreshStage = false;
		return;
	}
	if (!targetChanged && !stagesChanged && !m_refreshStage && unit->GetVersion() == m_cachedShaderVersion)
		return;
	if (m_codeGesture && m_codeEditor->getCode() != unit->code) FinishCodeGesture();
	m_cachedShaderVersion = unit->GetVersion();
	populateSections(unit, targetChanged || stagesChanged || m_refreshStage);
	m_refreshStage = false;
}

void ShaderEditorPanel::populateSections(const ShaderUnit* unit, bool objectChanged)
{
	{
		QSignalBlocker block(m_codeEditor);
		m_codeEditor->setCode(unit->code);
	}
	m_structureEditor->SetDocument(*unit, m_target, static_cast<ShaderType>(m_cachedStageType), m_readOnly, objectChanged);
	m_graphEditor->SetDocument(*unit, m_target, static_cast<ShaderType>(m_cachedStageType),
		unit->GetVersion(), m_readOnly || unit->parsed.ast.tree.empty(), objectChanged);
}

void ShaderEditorPanel::updateModePage()
{
	if (m_neural)
	{
		m_contentStack->setCurrentIndex(kCodeMode);
		m_diagnostics->setVisible(!m_diagnostics->text().isEmpty());
		return;
	}
	const int mode = m_modeGroup->checkedId();
	const bool showCreateGraph = mode == kGraphMode && !m_hasGraph;
	if (showCreateGraph)
		m_contentStack->setCurrentWidget(m_createGraphPage);
	else
		m_contentStack->setCurrentIndex(mode);
	m_diagnostics->setVisible(!m_diagnostics->text().isEmpty()
		&& !(showCreateGraph && !m_contentStack->isHidden()));
}

void ShaderEditorPanel::setShowEmptyState(bool show)
{
	if (m_showingEmptyState == show) return;
	m_showingEmptyState = show;
	m_emptyLabel->setVisible(show);
}

void ShaderEditorPanel::setShowCreateButton(bool show)
{
	if (m_showingCreateButton == show) return;
	m_showingCreateButton = show;
	m_createBtn->setVisible(show);
}

} // namespace neurus
