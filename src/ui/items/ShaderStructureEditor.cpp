#include "ui/items/ShaderStructureEditor.hpp"

#include "asset/data/shader/ShaderUnit.hpp"
#include "ui/delegates/ShaderFieldDelegate.hpp"
#include "ui/models/ShaderStructModel.hpp"
#include "ui/utils/I18n.hpp"
#include "ui/utils/StyleSheet.hpp"

#include <QHeaderView>
#include <QHBoxLayout>
#include <QLabel>
#include <QPushButton>
#include <QSignalBlocker>
#include <QTreeView>
#include <QVBoxLayout>

namespace neurus {

ShaderStructureEditor::ShaderStructureEditor(QWidget* parent) : QWidget(parent)
{
	auto* layout = new QVBoxLayout(this);
	layout->setContentsMargins(0, 0, 0, 0);
	auto* toolbar = new QHBoxLayout();
	m_remove = new QPushButton(this);
	m_remove->setObjectName("shaderStructureRemoveButton");
	m_openGraph = new QPushButton(this);
	m_openGraph->setObjectName("shaderStructureOpenGraphButton");
	toolbar->addWidget(m_remove);
	toolbar->addWidget(m_openGraph);
	toolbar->addStretch();
	layout->addLayout(toolbar);
	m_hint = new QLabel(this);
	m_hint->setWordWrap(true);
	m_hint->setTextFormat(Qt::PlainText);
	m_hint->setProperty("muted", true);
	layout->addWidget(m_hint);
	m_tree = new QTreeView(this);
	m_tree->setObjectName("shaderStructureTree");
	m_model = new ShaderStructModel(this);
	m_tree->setModel(m_model);
	auto* delegate = new ShaderFieldDelegate(this);
	m_tree->setItemDelegate(delegate);
	m_tree->setAlternatingRowColors(true);
	m_tree->setUniformRowHeights(true);
	m_tree->header()->setSectionResizeMode(QHeaderView::ResizeToContents);
	m_tree->header()->setStretchLastSection(true);
	layout->addWidget(m_tree, 1);
	connect(m_model, &ShaderStructModel::fieldEdited, this,
		[this](ShaderSection section, int index, int member, const QString& field, const QString& value) {
			if (!m_readOnly && m_valid)
				emit fieldEdited({m_target, m_stage, section, index, member, field.toStdString(), value.toStdString()});
		});
	connect(delegate, &ShaderFieldDelegate::addClicked, this, [this](const QModelIndex& index) {
		if (m_readOnly || !m_valid) return;
		const auto section = static_cast<ShaderSection>(index.data(ShaderStructModel::RoleSection).toInt());
		if (section == ShaderSection::StageSettings) return;
		const bool member = index.data(ShaderStructModel::RoleNodeType).toInt() == ShaderStructModel::NodeStructDef;
		emit fieldAdded({m_target, m_stage, section,
			member ? index.data(ShaderStructModel::RoleFieldIndex).toInt() : -1});
	});
	connect(m_tree->selectionModel(), &QItemSelectionModel::currentChanged, this, [this](const QModelIndex& index) {
		UpdateActions();
		const auto identity = index.data(ShaderStructModel::RoleDeclarationIdentity).toString();
		if (!identity.isEmpty()) emit declarationSelected(identity.toStdString());
	});
	connect(m_remove, &QPushButton::clicked, this, [this]() {
		if (!m_remove->isEnabled()) return;
		const auto index = m_tree->currentIndex();
		emit fieldRemoved({m_target, m_stage,
			static_cast<ShaderSection>(index.data(ShaderStructModel::RoleSection).toInt()),
			index.data(ShaderStructModel::RoleFieldIndex).toInt(),
			index.data(ShaderStructModel::RoleSubFieldIndex).toInt()});
	});
	connect(m_openGraph, &QPushButton::clicked, this, [this]() {
		if (!m_openGraph->isEnabled()) return;
		const auto index = m_tree->currentIndex();
		const bool function = index.isValid()
			&& index.data(ShaderStructModel::RoleSection).toInt() == static_cast<int>(ShaderSection::Functions)
			&& index.data(ShaderStructModel::RoleFieldIndex).toInt() >= 0;
		emit functionRequested(function ? index.data(ShaderStructModel::RoleFunctionIdentity).toString().toStdString() : "main");
	});
	Retranslate();
	Restyle();
}

void ShaderStructureEditor::SetDocument(const ShaderUnit& unit, const ShaderEditorTarget& target,
	ShaderType stage, bool readOnly, bool reset)
{
	m_target = target;
	m_stage = stage;
	m_valid = unit.parsed.ast.error.empty();
	const auto previous = m_tree->currentIndex();
	const int section = previous.data(ShaderStructModel::RoleSection).toInt();
	const int field = previous.data(ShaderStructModel::RoleFieldIndex).toInt();
	const int member = previous.data(ShaderStructModel::RoleSubFieldIndex).toInt();
	std::vector<std::pair<int, int>> expanded;
	if (!reset)
		for (int sectionRow = 0; sectionRow < m_model->rowCount(); ++sectionRow)
		{
			const auto parent = m_model->index(sectionRow, 0);
			for (int fieldRow = 0; fieldRow < m_model->rowCount(parent); ++fieldRow)
				if (m_tree->isExpanded(m_model->index(fieldRow, 0, parent))) expanded.emplace_back(sectionRow, fieldRow);
		}
	QSignalBlocker selectionSignals(m_tree->selectionModel());
	m_model->setShaderStruct(m_valid ? &unit.parsed : nullptr, unit.graph.get());
	m_tree->expandToDepth(0);
	for (const auto& [sectionRow, fieldRow] : expanded)
		m_tree->expand(m_model->index(fieldRow, 0, m_model->index(sectionRow, 0)));
	if (!reset && field >= 0)
	{
		const auto parent = m_model->index(section, 0);
		auto selected = m_model->index(field, 0, parent);
		if (member >= 0) selected = m_model->index(member, 0, selected);
		m_tree->setCurrentIndex(selected);
	}
	SetReadOnly(readOnly);
	Retranslate();
}

void ShaderStructureEditor::SetReadOnly(bool readOnly)
{
	m_readOnly = readOnly;
	m_tree->setEditTriggers(readOnly || !m_valid ? QAbstractItemView::NoEditTriggers
		: QAbstractItemView::DoubleClicked | QAbstractItemView::EditKeyPressed);
	UpdateActions();
}

void ShaderStructureEditor::ClearDocument()
{
	m_target = {};
	m_valid = false;
	m_readOnly = true;
	m_model->setShaderStruct(nullptr);
	Retranslate();
}

void ShaderStructureEditor::UpdateActions()
{
	const auto index = m_tree->currentIndex();
	const int section = index.data(ShaderStructModel::RoleSection).toInt();
	const bool field = index.isValid() && index.data(ShaderStructModel::RoleFieldIndex).toInt() >= 0;
	m_remove->setEnabled(field && m_valid && !m_readOnly && section != static_cast<int>(ShaderSection::StageSettings));
	m_openGraph->setEnabled(m_valid);
}

void ShaderStructureEditor::Retranslate()
{
	auto& i18n = I18n::instance();
	m_remove->setText(i18n.translate("Remove"));
	m_openGraph->setText(i18n.translate("Open Graph"));
	m_hint->setText(m_valid
		? i18n.translate("Shader interfaces, resource bindings, data types and function signatures.")
		: i18n.translate("Fix GLSL syntax in Code mode to inspect the current shader structure."));
	m_model->Retranslate();
	UpdateActions();
}

void ShaderStructureEditor::Restyle()
{
	setStyleSheet(LoadStyleSheet(":/qml/shader_editor.qss", palette()));
}

} // namespace neurus
