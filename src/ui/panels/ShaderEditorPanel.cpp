#include "ShaderEditorPanel.hpp"
#include "ui/utils/StyleSheet.hpp"

#include "items/CodeEditor.hpp"
#include "delegates/ShaderFieldDelegate.hpp"
#include "models/ShaderStructModel.hpp"
#include "ui/UIContext.hpp"
#include "ui/utils/I18n.hpp"
#include "ui/utils/Theme.hpp"
#include "asset/data/shader/ShaderUnit.hpp"
#include "asset/data/shader/ShaderStruct.hpp"

#include <QAbstractItemView>
#include <QComboBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QPushButton>
#include <QSizePolicy>
#include <QSignalBlocker>
#include <QStackedWidget>
#include <QTreeView>
#include <QVBoxLayout>

#include <vector>

namespace neurus
{

// =========================================================================
// Tree state helpers (file-local)
// =========================================================================

namespace
{

/** @brief Returns the row path of @p idx: [rootRow, ..., idxRow]. */
std::vector<int> indexPathOf(const QModelIndex& idx)
{
	std::vector<int> path;
	for (QModelIndex cur = idx; cur.isValid(); cur = cur.parent())
		path.insert(path.begin(), cur.row());
	return path;
}

/** @brief Collects row paths of all expanded nodes under @p parent. */
void collectExpandedPaths(QTreeView* tree, QAbstractItemModel* model,
                          const QModelIndex& parent, std::vector<std::vector<int>>& out)
{
	for (int row = 0; row < model->rowCount(parent); ++row)
	{
		QModelIndex idx = model->index(row, 0, parent);
		if (tree->isExpanded(idx))
		{
			out.push_back(indexPathOf(idx));
			collectExpandedPaths(tree, model, idx, out);
		}
	}
}

/** @brief Resolves a row path back to a QModelIndex after a model rebuild. */
QModelIndex indexFromPath(QAbstractItemModel* model, const std::vector<int>& path)
{
	QModelIndex parent;
	for (int row : path)
	{
		QModelIndex child = model->index(row, 0, parent);
		if (!child.isValid())
			return QModelIndex();
		parent = child;
	}
	return parent;
}

} // namespace

// =========================================================================
// Constructor
// =========================================================================

ShaderEditorPanel::ShaderEditorPanel(QWidget* parent)
	: UIPanel(kType, "Shader Editor", parent)
{
	auto* rootLayout = new QVBoxLayout(this);
	rootLayout->setContentsMargins(UiMetrics::PANEL_MARGIN, UiMetrics::PANEL_MARGIN,
		UiMetrics::PANEL_MARGIN, UiMetrics::PANEL_MARGIN);
	rootLayout->setSpacing(UiMetrics::SPACING);

	// --- Top toolbar (two rows) ---
	auto* toolbarContainer = new QVBoxLayout();
	toolbarContainer->setContentsMargins(0, 0, 0, 0);
	toolbarContainer->setSpacing(2);

	// Row 1: Mode + Stage
	auto* row1 = new QHBoxLayout();
	m_modeLabel = new QLabel("Mode:", this);
	row1->addWidget(m_modeLabel);
	m_modeCombo = new QComboBox(this);
	m_modeCombo->addItem("Code");
	m_modeCombo->addItem("Structure");
	m_modeCombo->setCurrentIndex(1);
	m_modeCombo->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
	row1->addWidget(m_modeCombo, 1);
	row1->addSpacing(8);
	m_stageLabel = new QLabel("Stage:", this);
	row1->addWidget(m_stageLabel);
	m_stageCombo = new QComboBox(this);
	m_stageCombo->setObjectName("shaderStageCombo");
	m_stageCombo->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
	row1->addWidget(m_stageCombo, 1);
	toolbarContainer->addLayout(row1);

	// Row 2: Compile + Save
	auto* row2 = new QHBoxLayout();
	m_compileBtn = new QPushButton("Compile", this);
	m_compileBtn->setObjectName("shaderCompileButton");
	m_compileBtn->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
	row2->addWidget(m_compileBtn, 1);
	m_saveBtn = new QPushButton("Save", this);
	m_saveBtn->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
	row2->addWidget(m_saveBtn, 1);
	toolbarContainer->addLayout(row2);

	rootLayout->addLayout(toolbarContainer);
	m_targetLabel = new QLabel(this);
	m_targetLabel->setTextFormat(Qt::PlainText);
	rootLayout->addWidget(m_targetLabel);
	m_diagnostics = new QLabel(this);
	m_diagnostics->setObjectName("shaderDiagnostics");
	m_diagnostics->setTextFormat(Qt::PlainText);
	m_diagnostics->setWordWrap(true);
	m_diagnostics->hide();
	rootLayout->addWidget(m_diagnostics);

	// --- Empty state label (shown above content stack in both modes) ---
	// Text is filled in by Retranslate() once the widget tree is built.
	m_emptyLabel = new QLabel(this);
	m_emptyLabel->setAlignment(Qt::AlignCenter);
	m_emptyLabel->setProperty("muted", true);
	m_emptyLabel->setVisible(false);
	m_emptyLabel->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
	rootLayout->addWidget(m_emptyLabel);

	// --- Create Shader button (shown above content stack in both modes) ---
	m_createBtn = new QPushButton("Create Shader", this);
	m_createBtn->setObjectName("shaderCreateButton");
	m_createBtn->setVisible(false);
	m_createBtn->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
	rootLayout->addWidget(m_createBtn);

	// --- Content stack ---
	m_contentStack = new QStackedWidget(this);

	// Page 0: Code Editor
	auto* codePage = new QWidget();
	auto* codeLayout = new QVBoxLayout(codePage);
	codeLayout->setContentsMargins(0, 0, 0, 0);
	m_codeEditor = new CodeEditor(this);
	m_codeEditor->setLanguage(CodeEditor::Language::GLSL);
	codeLayout->addWidget(m_codeEditor);
	m_contentStack->addWidget(codePage);

	// Page 1: Struct Editor
	auto* structPage = new QWidget();
	auto* structPageLayout = new QVBoxLayout(structPage);
	structPageLayout->setContentsMargins(0, 0, 0, 0);
	structPageLayout->setSpacing(2);

	auto* treeToolbar = new QHBoxLayout();
	m_removeBtn = new QPushButton("-", structPage);
	m_removeBtn->setToolTip("Remove entry");
	m_removeBtn->setFixedSize(24, 24);
	m_removeBtn->setEnabled(false);
	treeToolbar->addWidget(m_removeBtn);
	treeToolbar->addStretch();
	structPageLayout->addLayout(treeToolbar);

	m_treeView = new QTreeView(structPage);
	m_model = new ShaderStructModel(this);
	m_delegate = new ShaderFieldDelegate(this);
	m_treeView->setModel(m_model);
	m_treeView->setItemDelegate(m_delegate);

	// "+" clicks on section / struct-def rows flow through the delegate (no
	// per-row index widgets, which fought with frequent model resets and
	// macOS accessibility).
	QObject::connect(m_delegate, &ShaderFieldDelegate::addClicked,
	                 this, &ShaderEditorPanel::handleAddClick);
	m_treeView->setAlternatingRowColors(true);
	m_treeView->setUniformRowHeights(true);
	m_treeView->setSelectionBehavior(QAbstractItemView::SelectRows);
	m_treeView->setSelectionMode(QAbstractItemView::SingleSelection);
	m_treeView->setIndentation(12);  // tighter indentation so struct members have more space

	Restyle();
	structPageLayout->addWidget(m_treeView, 1);

	m_contentStack->addWidget(structPage);

	// Default to Struct Editor
	m_contentStack->setCurrentIndex(1);

	rootLayout->addWidget(m_contentStack, 1);

	// --- Mode combo -> switch pages ---
	QObject::connect(m_modeCombo, QOverload<int>::of(&QComboBox::currentIndexChanged),
	                 m_contentStack, &QStackedWidget::setCurrentIndex);

	// --- Compile button -> emit with unitType (0=Code, 1=Struct) ---
	QObject::connect(m_compileBtn, &QPushButton::clicked, this, [this]()
	{
		if (!m_readOnly && m_target.shaderUid != 0)
		{
			int unitType = (m_contentStack->currentIndex() == 0) ? 0 : 1;
			FinishCodeGesture();
			emit compileRequested({m_target, static_cast<ShaderType>(m_cachedStageType), unitType == 1});
		}
	});

	// --- CodeEditor text changes -> codeEdited event ---
	QObject::connect(m_codeEditor, &CodeEditor::codeChanged, this, [this](const std::string& code)
	{
		if (!m_readOnly && m_target.shaderUid != 0)
		{
			BeginCodeGesture();
			emit codeEdited({m_target, static_cast<ShaderType>(m_cachedStageType), code});
		}
	});

	// --- CodeEditor focus in/out -> gesture brackets for undo coalescing ---
	// A keystroke burst between focus-in and focus-out collapses to one undo
	// entry recorded on focus-out (debounce_discrete).
	QObject::connect(m_codeEditor, &CodeEditor::editingStarted, this, [this]()
	{
		BeginCodeGesture();
	});
	QObject::connect(m_codeEditor, &CodeEditor::editingFinished, this, [this]()
	{
		FinishCodeGesture();
	});

	// --- Create Shader button -> UI import event ---
	QObject::connect(m_createBtn, &QPushButton::clicked, this, [this]()
	{
		if (m_target.objectUid || m_target.graphUid)
			emit shaderCreateRequested({m_target});
	});

	// --- Stage combo change -> invalidate cache ---
	QObject::connect(m_stageCombo, QOverload<int>::of(&QComboBox::currentIndexChanged),
	                 this, [this](int index) {
		FinishCodeGesture();
		if (index >= 0) m_cachedStageType = m_stageCombo->itemData(index).toInt();
		m_refreshStage = true;
		m_codeEditor->setReadOnly(true);
		m_treeView->setEnabled(false);
	});

	// --- Tree model edits -> structEdited event ---
	QObject::connect(m_model, &ShaderStructModel::fieldEdited,
	                 this, [this](ShaderSection section, int fieldIndex, int subFieldIndex,
	                        const QString& field, const QString& value) {
		if (!m_readOnly && m_target.shaderUid != 0)
		{
			FinishCodeGesture();
			emit structEdited({m_target, static_cast<ShaderType>(m_cachedStageType), section,
			                   fieldIndex, subFieldIndex, field.toStdString(), value.toStdString()});
			m_cachedShaderVersion = -1;  // invalidate cache -> re-read on next Refresh
		}
	});

	// Start with empty state
	setShowEmptyState(true);

	// Apply the active language (toolbar was built with English literals).
	Retranslate();
}

ShaderEditorPanel::~ShaderEditorPanel()
{
	// QWidget destroys children after this class's target/gesture members are gone.
	// A code highlighter can emit text changes during its destruction.
	for (auto* child : findChildren<QObject*>())
		QObject::disconnect(child, nullptr, this, nullptr);
}

// =========================================================================
// Retranslate - re-apply toolbar / button texts in the active language
// =========================================================================

void ShaderEditorPanel::Restyle()
{
	m_treeView->setStyleSheet(LoadStyleSheet(":/qml/shader_editor.qss", palette()));
}

void ShaderEditorPanel::Retranslate()
{
	auto& i18n = I18n::instance();

	m_modeLabel->setText(i18n.translate("Mode:"));
	m_modeCombo->setItemText(0, i18n.translate("Code"));
	m_modeCombo->setItemText(1, i18n.translate("Structure"));
	m_stageLabel->setText(i18n.translate("Stage:"));
	// VERTEX / FRAGMENT are GLSL keywords — intentionally untranslated.
	m_compileBtn->setText(i18n.translate("Compile"));
	m_saveBtn->setText(i18n.translate("Save"));
	m_emptyLabel->setText(i18n.translate("No shader target selected"));
	m_createBtn->setText(i18n.translate("Create Shader"));
	m_removeBtn->setToolTip(i18n.translateCtx("Remove entry", "Tooltip"));

	// The structure tree's column headers and section titles are model-side.
	m_model->Retranslate();
}

// =========================================================================
// Refresh
// =========================================================================

void ShaderEditorPanel::BeginCodeGesture()
{
	if (m_codeGesture || m_readOnly || !m_target.shaderUid) return;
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
	m_diagnostics->setText(QString::fromStdString(view.error));
	m_diagnostics->setVisible(!view.error.empty());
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
	for (const auto& stage : view.stages)
		if (static_cast<int>(stage.stage) == m_cachedStageType) unit = stage.unit;
	setShowEmptyState(!unit && !view.canCreate);
	m_contentStack->setVisible(unit != nullptr);
	m_stageCombo->setEnabled(unit != nullptr);
	m_compileBtn->setEnabled(unit && !m_readOnly);
	m_saveBtn->setEnabled(false);
	m_removeBtn->setVisible(unit && !m_readOnly);
	m_treeView->setEnabled(unit != nullptr);
	m_treeView->setEditTriggers(m_readOnly ? QAbstractItemView::NoEditTriggers
	    : QAbstractItemView::DoubleClicked | QAbstractItemView::EditKeyPressed);
	m_codeEditor->setReadOnly(m_readOnly);
	if (!unit)
	{
		m_cachedShaderVersion = -1;
		return;
	}
	if (!targetChanged && !stagesChanged && !m_refreshStage && unit->GetVersion() == m_cachedShaderVersion)
		return;
	// Undo/redo or external compilation can end the Editor's gesture while this
	// widget retains focus. Start a fresh gesture on the next keystroke.
	if (m_codeGesture && m_codeEditor->getCode() != unit->code)
		FinishCodeGesture();
	m_cachedShaderVersion = unit->GetVersion();
	populateSections(unit, targetChanged || stagesChanged || m_refreshStage);
	m_refreshStage = false;
}

// =========================================================================
// populateSections
// =========================================================================

void ShaderEditorPanel::populateSections(const ShaderUnit* unit, bool objectChanged)
{
	const auto& parsed = unit->parsed;

	// Populate code editor with generated source.
	{
		QSignalBlocker block(m_codeEditor);
		m_codeEditor->setCode(unit->code);
	}

	// Remember expanded sections and the selection before the model rebuild:
	// beginResetModel()/endResetModel() clears both, which would collapse every
	// section and drop the selected row on every refresh.
	std::vector<std::vector<int>> expandedPaths;
	std::vector<int> currentPath;
	const bool hadFocus = m_treeView->hasFocus();
	if (!objectChanged)
	{
		collectExpandedPaths(m_treeView, m_model, QModelIndex(), expandedPaths);
		QModelIndex current = m_treeView->currentIndex();
		if (current.isValid())
			currentPath = indexPathOf(current);
	}

	// Only expand all when the object changes; a plain refresh preserves the
	// current collapse state.
	m_model->setShaderStruct(&parsed);
	if (objectChanged)
	{
		m_treeView->expandAll();
	}
	else
	{
		for (const auto& path : expandedPaths)
		{
			QModelIndex idx = indexFromPath(m_model, path);
			if (idx.isValid())
				m_treeView->setExpanded(idx, true);
		}

		// Restore the selection so clicking "+" keeps the previously selected row.
		if (!currentPath.empty())
		{
			QModelIndex idx = indexFromPath(m_model, currentPath);
			if (idx.isValid())
				m_treeView->setCurrentIndex(idx);
		}
	}

	// Span the title across the full row for section headers and struct-def
	// rows. Re-applied on every populate because the model reset clears spans.
	for (int row = 0; row < m_model->rowCount(QModelIndex()); ++row)
	{
		QModelIndex sectionIdx = m_model->index(row, 0, QModelIndex());
		m_treeView->setFirstColumnSpanned(row, QModelIndex(), true);
		for (int child = 0; child < m_model->rowCount(sectionIdx); ++child)
		{
			QModelIndex childIdx = m_model->index(child, 0, sectionIdx);
			if (childIdx.data(ShaderStructModel::RoleNodeType).toInt() ==
			    ShaderStructModel::NodeStructDef)
			{
				m_treeView->setFirstColumnSpanned(child, sectionIdx, true);
			}
		}
	}

	// The model reset drops the view's keyboard focus. Restore it so window
	// shortcuts keep working: with no focus widget, key input can be swallowed
	// until the user clicks elsewhere.
	if (hadFocus)
		m_treeView->setFocus();
}

// =========================================================================
// Per-row add handling (delegate-painted "+" column -> handleAddClick)
// =========================================================================

void ShaderEditorPanel::handleAddClick(const QModelIndex& index)
{
	if (m_readOnly || !m_target.shaderUid || !index.isValid())
		return;

	m_treeView->expand(index);  // reveal the appended row

	// Section row -> append to that section; struct def row -> add a member field.
	int nodeType = index.data(ShaderStructModel::RoleNodeType).toInt();
	ShaderSection section = static_cast<ShaderSection>(index.data(ShaderStructModel::RoleSection).toInt());
	int subFieldIndex = -1;
	if (nodeType == ShaderStructModel::NodeStructDef)
		subFieldIndex = index.data(ShaderStructModel::RoleFieldIndex).toInt();

	FinishCodeGesture();
	emit fieldAdded({m_target, static_cast<ShaderType>(m_cachedStageType), section, subFieldIndex});
	m_cachedShaderVersion = -1;  // invalidate cache -> re-read on next Refresh
}

// =========================================================================
// State visibility helpers
// =========================================================================

void ShaderEditorPanel::setShowEmptyState(bool show)
{
	if (m_showingEmptyState == show) return;
	m_showingEmptyState = show;
	m_emptyLabel->setVisible(show);

	// Hide all content when showing empty state
	if (m_codeEditor) m_codeEditor->setVisible(!show);
	m_treeView->setVisible(!show);
	m_removeBtn->setVisible(!show);
}

void ShaderEditorPanel::setShowCreateButton(bool show)
{
	if (m_showingCreateButton == show) return;
	m_showingCreateButton = show;
	m_createBtn->setVisible(show);
}

} // namespace neurus
