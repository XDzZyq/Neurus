#include "ui/items/ShaderAstEditor.hpp"

#include "ui/items/CodeEditor.hpp"
#include "ui/items/NodeEditor.hpp"
#include "ui/models/ShaderExpressionModel.hpp"
#include "ui/utils/I18n.hpp"
#include "ui/utils/StyleSheet.hpp"

#include <QtNodes/BasicGraphicsScene>
#include <QtNodes/internal/NodeGraphicsObject.hpp>
#include <QComboBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QPushButton>
#include <QSignalBlocker>
#include <QSplitter>
#include <QTreeWidget>
#include <QTreeWidgetItemIterator>
#include <QVBoxLayout>

#include <algorithm>
#include <map>
#include <memory>
#include <set>

namespace neurus {

ShaderAstEditor::ShaderAstEditor(View view, QWidget* parent)
	: QWidget(parent), m_view(view)
{
	auto* layout = new QVBoxLayout(this);
	layout->setContentsMargins(0, 0, 0, 0);
	layout->setSpacing(4);
	auto* toolbar = new QHBoxLayout();
	if (view == View::Graph)
	{
		m_functionLabel = new QLabel(this);
		toolbar->addWidget(m_functionLabel);
		m_functions = new QComboBox(this);
		m_functions->setObjectName("shaderGraphFunctionCombo");
		toolbar->addWidget(m_functions, 1);
		m_fit = new QPushButton(this);
		m_fit->setObjectName("shaderGraphFitButton");
		toolbar->addWidget(m_fit);
	}
	else toolbar->addStretch();
	m_add = new QPushButton(this);
	m_add->setObjectName(view == View::Graph ? "shaderGraphAddButton" : "shaderStructureAddButton");
	m_remove = new QPushButton(this);
	m_remove->setObjectName(view == View::Graph ? "shaderGraphRemoveButton" : "shaderStructureRemoveButton");
	toolbar->addWidget(m_add);
	toolbar->addWidget(m_remove);
	layout->addLayout(toolbar);
	m_hint = new QLabel(this);
	m_hint->setTextFormat(Qt::PlainText);
	m_hint->setWordWrap(true);
	m_hint->setProperty("muted", true);
	layout->addWidget(m_hint);
	auto* splitter = new QSplitter(Qt::Vertical, this);
	if (view == View::Structure)
	{
		m_tree = new QTreeWidget(splitter);
		m_tree->setObjectName("shaderAstStructureTree");
		m_tree->setColumnCount(2);
		m_tree->setUniformRowHeights(true);
		m_tree->setAlternatingRowColors(true);
		m_tree->setSelectionMode(QAbstractItemView::SingleSelection);
		m_tree->setEditTriggers(QAbstractItemView::NoEditTriggers);
		m_tree->header()->setSectionResizeMode(0, QHeaderView::Stretch);
		m_tree->header()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
		connect(m_tree, &QTreeWidget::currentItemChanged, this, [this](QTreeWidgetItem* item) {
			SelectNode(item ? item->data(0, Qt::UserRole).toString().toStdString() : std::string{});
		});
	}
	else
	{
		auto model = std::make_unique<ShaderExpressionModel>();
		m_graph = model.get();
		m_canvas = new NodeEditor(std::move(model), splitter);
		m_canvas->setObjectName("shaderExpressionCanvas");
		m_canvas->SetLabelEditingEnabled(false);
		connect(m_canvas, &NodeEditor::nodeSelected, this, [this](QtNodes::NodeId id) {
			const auto* node = m_graph->AstNode(id);
			SelectNode(node ? node->id : std::string{});
		});
		connect(m_canvas, &NodeEditor::nodeMoveRequested, this, [this](QtNodes::NodeId id, QPointF pos) {
			m_graph->MoveNode(id, pos);
		});
		connect(m_canvas, &NodeEditor::connectionRequested, this, [this](QtNodes::ConnectionId link) {
			if (!m_graph->connectionPossible(link)) return;
			const auto* source = m_graph->AstNode(link.outNodeId);
			const auto* target = m_graph->AstNode(link.inNodeId);
			Submit(ShaderAstEditKind::Connect, target->id, {}, source->id,
			       m_graph->OperandIndex(link.inNodeId, link.inPortIndex));
		});
		connect(m_functions, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this]() {
			SelectNode({});
			RebuildGraph(false);
			m_canvas->FitDocument();
		});
		connect(m_fit, &QPushButton::clicked, m_canvas, &NodeEditor::FitDocument);
	}
	auto* inspector = new QWidget(splitter);
	auto* inspectorLayout = new QVBoxLayout(inspector);
	inspectorLayout->setContentsMargins(0, 0, 0, 0);
	auto* inspectorHeader = new QHBoxLayout();
	m_selectionLabel = new QLabel(inspector);
	m_selectionLabel->setTextFormat(Qt::PlainText);
	m_selectionLabel->setWordWrap(true);
	inspectorHeader->addWidget(m_selectionLabel, 1);
	m_apply = new QPushButton(inspector);
	m_apply->setObjectName(view == View::Graph ? "shaderGraphApplyButton" : "shaderStructureApplyButton");
	inspectorHeader->addWidget(m_apply);
	inspectorLayout->addLayout(inspectorHeader);
	m_source = new CodeEditor(inspector);
	m_source->setObjectName(view == View::Graph ? "shaderGraphNodeSource" : "shaderStructureNodeSource");
	m_source->setLanguage(CodeEditor::Language::GLSL);
	inspectorLayout->addWidget(m_source);
	splitter->setStretchFactor(0, 3);
	splitter->setStretchFactor(1, 1);
	layout->addWidget(splitter, 1);
	connect(m_apply, &QPushButton::clicked, this, [this]() {
		if (const auto* node = SelectedNode()) Submit(ShaderAstEditKind::Replace, node->id, m_source->getCode());
	});
	connect(m_add, &QPushButton::clicked, this, &ShaderAstEditor::AddNode);
	connect(m_remove, &QPushButton::clicked, this, [this]() {
		if (const auto* node = SelectedNode()) Submit(ShaderAstEditKind::Remove, node->id);
	});
	connect(m_source, &CodeEditor::codeChanged, this, [this]() { UpdateActions(); });
	Retranslate();
	Restyle();
	SelectNode({});
}

ShaderAstEditor::~ShaderAstEditor()
{
	for (auto* child : findChildren<QObject*>()) QObject::disconnect(child, nullptr, this, nullptr);
}

const ShaderAstNode* ShaderAstEditor::FindNode(const std::string& id) const
{
	const auto found = std::ranges::find(m_nodes, id, &ShaderAstNode::id);
	return found == m_nodes.end() ? nullptr : &*found;
}

const ShaderAstNode* ShaderAstEditor::SelectedNode() const { return FindNode(m_selected); }

void ShaderAstEditor::SetDocument(const ShaderAstDocument& document, const ShaderEditorTarget& target,
                                ShaderType stage, int revision, bool readOnly, bool reset)
{
	m_target = target;
	m_stage = stage;
	m_revision = revision;
	m_readOnly = readOnly;
	m_parseValid = document.error.empty() && !document.tree.empty();
	m_nodes = m_parseValid ? document.nodes : std::vector<ShaderAstNode>{};
	m_documentGraph = m_parseValid ? document.graph : nullptr;
	if (reset) m_selected.clear();
	if (m_tree) RebuildTree(reset);
	if (m_functions)
	{
		const auto previous = reset ? QString{} : m_functions->currentData().toString();
		QSignalBlocker block(m_functions);
		m_functions->clear();
		for (const auto& node : m_nodes)
			if (node.kind == "function")
				m_functions->addItem(QString::fromStdString(node.label), QString::fromStdString(node.id));
		int index = m_functions->findData(previous);
		m_functions->setCurrentIndex(index < 0 ? 0 : index);
		RebuildGraph(reset);
		if (reset) m_canvas->FitDocument();
	}
	SelectNode(m_selected);
	Retranslate();
}

void ShaderAstEditor::SetReadOnly(bool readOnly)
{
	m_readOnly = readOnly;
	if (m_graph) m_graph->SetEditable(!readOnly && m_parseValid);
	UpdateActions();
}

void ShaderAstEditor::SelectNode(const std::string& id)
{
	m_selected = id;
	const auto* node = SelectedNode();
	QSignalBlocker block(m_source);
	m_source->setCode(node ? node->source : std::string{});
	m_selectionLabel->setText(node ? QString::fromStdString(node->label)
	    : I18n::instance().translate("Select a shader node to edit"));
	UpdateActions();
}

void ShaderAstEditor::RebuildTree(bool reset)
{
	std::set<std::string> expanded;
	if (!reset)
		for (QTreeWidgetItemIterator it(m_tree); *it; ++it)
			if ((*it)->isExpanded()) expanded.insert((*it)->data(0, Qt::UserRole).toString().toStdString());
	QSignalBlocker block(m_tree);
	m_tree->clear();
	std::map<std::string, QTreeWidgetItem*> items;
	for (const auto& node : m_nodes)
	{
		auto* item = new QTreeWidgetItem();
		item->setText(0, QString::fromStdString(node.label).simplified().left(100));
		item->setText(1, QString::fromStdString(node.kind));
		item->setData(0, Qt::UserRole, QString::fromStdString(node.id));
		item->setToolTip(0, QString::fromStdString(node.source).toHtmlEscaped());
		items.emplace(node.id, item);
	}
	for (const auto& node : m_nodes)
	{
		auto* item = items.at(node.id);
		const auto parent = items.find(node.parent);
		if (parent != items.end() && parent->second != item) parent->second->addChild(item);
		else m_tree->addTopLevelItem(item);
		item->setExpanded(reset ? node.parent.empty() : expanded.contains(node.id));
		if (node.id == m_selected) m_tree->setCurrentItem(item);
	}
}

void ShaderAstEditor::RebuildGraph(bool resetLayout)
{
	m_canvas->CancelActiveGesture();
	const auto function = m_functions->currentData().toString().toStdString();
	m_graph->Rebuild(m_documentGraph.get(), function, !m_readOnly && m_parseValid,
	                 m_canvas->Scene().nodeGeometry(), resetLayout);
	for (auto id : m_graph->allNodeIds())
	{
		auto* item = m_canvas->Scene().nodeGraphicsObject(id);
		const auto* node = m_graph->AstNode(id);
		item->setToolTip(QString::fromStdString(node->source).toHtmlEscaped());
		item->setSelected(node->id == m_selected);
	}
}

std::string ShaderAstEditor::AppendParent() const
{
	const auto* node = SelectedNode();
	for (std::size_t depth = 0; node && depth <= m_nodes.size(); ++depth)
	{
		if (node->kind == "function" || node->kind == "block") return node->id;
		node = FindNode(node->parent);
	}
	return m_functions ? m_functions->currentData().toString().toStdString() : std::string{};
}

void ShaderAstEditor::UpdateActions()
{
	const auto* node = SelectedNode();
	const bool editable = !m_readOnly && m_parseValid && m_target.shaderUid != 0;
	m_source->setReadOnly(!editable || !node);
	m_apply->setEnabled(editable && node && m_source->getCode() != node->source);
	m_add->setEnabled(editable && (m_view == View::Structure || !AppendParent().empty()));
	const auto* parent = node ? FindNode(node->parent) : nullptr;
	m_remove->setEnabled(editable && node && !node->expression
	    && (node->parent.empty() || (parent && (parent->kind == "function" || parent->kind == "block"))));
}

void ShaderAstEditor::Submit(ShaderAstEditKind kind, const std::string& node, const std::string& source,
                             const std::string& sourceNode, std::size_t input)
{
	if (m_readOnly || !m_parseValid || !m_target.shaderUid) return;
	editor::intent::EditEditorShaderAst edit;
	edit.target = m_target;
	edit.stage = m_stage;
	edit.revision = m_revision;
	edit.kind = kind;
	edit.node = node;
	edit.source = source;
	edit.sourceNode = sourceNode;
	edit.input = input;
	emit editRequested(edit);
}

void ShaderAstEditor::AddNode()
{
	if (m_readOnly || !m_parseValid) return;
	const auto parent = AppendParent();
	const auto target = m_target;
	const auto stage = m_stage;
	const auto revision = m_revision;
	auto& i18n = I18n::instance();
	QDialog dialog(this);
	dialog.setWindowTitle(i18n.translate("Add shader node"));
	dialog.resize(520, 320);
	auto* layout = new QVBoxLayout(&dialog);
	auto* description = new QLabel(parent.empty() ? i18n.translate("New shader declaration")
	    : i18n.translate("Append a statement to the selected block"), &dialog);
	description->setWordWrap(true);
	layout->addWidget(description);
	auto* source = new CodeEditor(&dialog);
	source->setLanguage(CodeEditor::Language::GLSL);
	source->setCode(parent.empty() ? "layout(location = 0) out vec4 outputColor;" : "float value = 0.0;");
	layout->addWidget(source, 1);
	auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
	buttons->button(QDialogButtonBox::Ok)->setText(i18n.translate("Add"));
	buttons->button(QDialogButtonBox::Cancel)->setText(i18n.translate("Cancel"));
	layout->addWidget(buttons);
	connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
	connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
	if (dialog.exec() == QDialog::Accepted && target == m_target && stage == m_stage && revision == m_revision)
		Submit(ShaderAstEditKind::Append, parent, source->getCode());
}

void ShaderAstEditor::Retranslate()
{
	auto& i18n = I18n::instance();
	m_apply->setText(i18n.translate("Apply"));
	m_add->setText(i18n.translate("Add"));
	m_remove->setText(i18n.translate("Remove"));
	if (m_fit) m_fit->setText(i18n.translate("Fit"));
	if (m_functionLabel) m_functionLabel->setText(i18n.translate("Function:"));
	if (m_tree) m_tree->setHeaderLabels({i18n.translate("Shader structure"), i18n.translate("Kind")});
	if (!m_parseValid)
		m_hint->setText(i18n.translate("Fix GLSL syntax in Code mode to edit the shader structure and graph."));
	else if (m_view == View::Graph && m_functions->count() == 0)
		m_hint->setText(i18n.translate("This shader has no function bodies to display."));
	else if (m_view == View::Graph)
		m_hint->setText(i18n.translate("Drag an expression output to replace an operand. Control-flow blocks retain statement order."));
	else
		m_hint->setText(i18n.translate("Select a declaration, statement or expression, edit its GLSL, then Apply."));
	if (!SelectedNode()) m_selectionLabel->setText(i18n.translate("Select a shader node to edit"));
	UpdateActions();
}

void ShaderAstEditor::Restyle()
{
	setStyleSheet(LoadStyleSheet(":/qml/shader_editor.qss", palette()));
	if (m_canvas)
	{
		m_canvas->resetCachedContent();
		m_canvas->scene()->update();
		m_canvas->viewport()->update();
	}
}

} // namespace neurus
