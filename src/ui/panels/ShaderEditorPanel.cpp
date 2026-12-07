#include "ShaderEditorPanel.hpp"

#include "ui/items/CodeEditor.hpp"
#include "ui/items/ShaderStructureEditor.hpp"
#include "ui/items/ShaderComputationEditor.hpp"
#include "ui/UIContext.hpp"
#include "ui/utils/I18n.hpp"
#include "ui/utils/Theme.hpp"
#include "asset/data/shader/ShaderUnit.hpp"

#include <QComboBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QPushButton>
#include <QSignalBlocker>
#include <QStackedWidget>
#include <QVBoxLayout>

namespace neurus {

ShaderEditorPanel::ShaderEditorPanel(QWidget* parent)
	: UIPanel(kType, "Shader Editor", parent)
{
	auto* root = new QVBoxLayout(this);
	root->setContentsMargins(UiMetrics::PANEL_MARGIN, UiMetrics::PANEL_MARGIN,
	                        UiMetrics::PANEL_MARGIN, UiMetrics::PANEL_MARGIN);
	root->setSpacing(UiMetrics::SPACING);
	auto* modes = new QHBoxLayout();
	m_modeLabel = new QLabel(this);
	m_modeCombo = new QComboBox(this);
	m_modeCombo->setObjectName("shaderModeCombo");
	m_modeCombo->addItems({"Code", "Structure", "Shader Graph"});
	m_modeCombo->setCurrentIndex(1);
	modes->addWidget(m_modeLabel);
	modes->addWidget(m_modeCombo, 1);
	m_stageLabel = new QLabel(this);
	m_stageCombo = new QComboBox(this);
	m_stageCombo->setObjectName("shaderStageCombo");
	modes->addWidget(m_stageLabel);
	modes->addWidget(m_stageCombo, 1);
	root->addLayout(modes);
	auto* actions = new QHBoxLayout();
	m_compileBtn = new QPushButton(this);
	m_compileBtn->setObjectName("shaderCompileButton");
	m_saveBtn = new QPushButton(this);
	actions->addWidget(m_compileBtn, 1);
	actions->addWidget(m_saveBtn, 1);
	root->addLayout(actions);
	m_targetLabel = new QLabel(this);
	m_targetLabel->setTextFormat(Qt::PlainText);
	root->addWidget(m_targetLabel);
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
	m_createBtn = new QPushButton(this);
	m_createBtn->setObjectName("shaderCreateButton");
	m_createBtn->hide();
	root->addWidget(m_createBtn);
	m_contentStack = new QStackedWidget(this);
	m_codeEditor = new CodeEditor(this);
	m_codeEditor->setLanguage(CodeEditor::Language::GLSL);
	m_contentStack->addWidget(m_codeEditor);
	m_structureEditor = new ShaderStructureEditor(this);
	m_contentStack->addWidget(m_structureEditor);
	m_graphEditor = new ShaderComputationEditor(this);
	m_contentStack->addWidget(m_graphEditor);
	m_contentStack->setCurrentIndex(1);
	root->addWidget(m_contentStack, 1);

	connect(m_modeCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this](int mode) {
		FinishCodeGesture();
		m_contentStack->setCurrentIndex(mode);
	});
	connect(m_compileBtn, &QPushButton::clicked, this, [this]() {
		if (m_readOnly || !m_target.shaderUid || m_refreshStage) return;
		FinishCodeGesture();
		emit compileRequested({m_target, static_cast<ShaderType>(m_cachedStageType), m_modeCombo->currentIndex() == 1});
	});
	connect(m_codeEditor, &CodeEditor::codeChanged, this, [this](const std::string& code) {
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
		m_modeCombo->setCurrentIndex(2);
		m_graphEditor->SelectFunction(name);
	});
	connect(m_structureEditor, &ShaderStructureEditor::declarationSelected,
		m_graphEditor, &ShaderComputationEditor::SelectDeclaration);
	connect(m_createBtn, &QPushButton::clicked, this, [this]() {
		if (m_target.objectUid || m_target.graphUid) emit shaderCreateRequested({m_target});
	});
	connect(m_stageCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this](int index) {
		FinishCodeGesture();
		if (index >= 0) m_cachedStageType = m_stageCombo->itemData(index).toInt();
		m_refreshStage = true;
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
	m_modeLabel->setText(i18n.translate("Mode:"));
	m_modeCombo->setItemText(0, i18n.translate("Code"));
	m_modeCombo->setItemText(1, i18n.translate("Structure"));
	m_modeCombo->setItemText(2, i18n.translate("Shader Graph"));
	m_stageLabel->setText(i18n.translate("Stage:"));
	m_compileBtn->setText(i18n.translate("Compile"));
	m_saveBtn->setText(i18n.translate("Save"));
	m_emptyLabel->setText(i18n.translate("No shader target selected"));
	m_createBtn->setText(i18n.translate("Create Shader"));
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
	const bool targetChanged = view.target != m_target;
	if (targetChanged) FinishCodeGesture();
	m_target = view.target;
	m_readOnly = view.readOnly;
	m_targetLabel->setText(QString::fromStdString(view.label));
	setShowCreateButton(view.canCreate);
	bool stagesChanged = static_cast<int>(view.stages.size()) != m_stageCombo->count();
	for (int i = 0; !stagesChanged && i < m_stageCombo->count(); ++i)
		stagesChanged = m_stageCombo->itemData(i).toInt() != static_cast<int>(view.stages[i].stage);
	if (stagesChanged)
	{
		FinishCodeGesture();
		QSignalBlocker block(m_stageCombo);
		m_stageCombo->clear();
		for (const auto& stage : view.stages)
		{
			const int value = static_cast<int>(stage.stage);
			const char* name = value == 0 ? "VERTEX" : value == 1 ? "FRAGMENT" : value == 2 ? "COMPUTE" : "GEOMETRY";
			m_stageCombo->addItem(name, value);
		}
		int index = m_stageCombo->findData(m_cachedStageType);
		if (index < 0 && !view.stages.empty()) index = 0;
		m_stageCombo->setCurrentIndex(index);
		if (index >= 0) m_cachedStageType = m_stageCombo->itemData(index).toInt();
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
	m_diagnostics->setVisible(!error.empty());
	setShowEmptyState(!unit && !view.canCreate);
	m_contentStack->setVisible(unit != nullptr);
	m_stageCombo->setEnabled(unit != nullptr);
	m_compileBtn->setEnabled(unit && !m_readOnly);
	m_saveBtn->setEnabled(false);
	m_codeEditor->setReadOnly(!unit || m_readOnly);
	m_structureEditor->SetReadOnly(!unit || m_readOnly);
	m_graphEditor->SetReadOnly(!unit || m_readOnly);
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
		unit->GetVersion(), m_readOnly, objectChanged);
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
