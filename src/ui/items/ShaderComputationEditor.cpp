#include "ui/items/ShaderComputationEditor.hpp"

#include "asset/data/shader/ShaderUnit.hpp"
#include "ui/items/NodeEditor.hpp"
#include "ui/models/ShaderComputationModel.hpp"
#include "ui/utils/I18n.hpp"
#include "ui/utils/StyleSheet.hpp"

#include <QtNodes/BasicGraphicsScene>
#include <QtNodes/internal/NodeGraphicsObject.hpp>
#include <QApplication>
#include <QComboBox>
#include <QCursor>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QGraphicsPathItem>
#include <QGraphicsSimpleTextItem>
#include <QHBoxLayout>
#include <QInputDialog>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMenu>
#include <QPainterPath>
#include <QPen>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QShortcut>
#include <QSignalBlocker>
#include <QTextEdit>
#include <QTimer>
#include <QVBoxLayout>
#include <QWidgetAction>

#include <algorithm>
#include <functional>
#include <map>
#include <set>

namespace neurus {
namespace {
QStringList operationChoices(ShaderNodeKind kind)
{
	switch (kind)
	{
	case ShaderNodeKind::Math: return {"+", "-", "*", "/", "min", "max", "clamp", "mix", "abs", "sqrt", "pow", "sin", "cos"};
	case ShaderNodeKind::VectorMath: return {"normalize", "+", "-", "*", "/", "dot", "cross", "length", "distance", "reflect", "refract"};
	case ShaderNodeKind::MatrixMath: return {"*", "transpose", "inverse"};
	case ShaderNodeKind::TextureSample: return {"texture", "textureLod", "texelFetch"};
	default: return {};
	}
}

QStringList valueTypes()
{
	return {"float", "vec2", "vec3", "vec4", "int", "ivec2", "ivec3", "ivec4",
		"uint", "uvec2", "uvec3", "uvec4", "bool", "bvec2", "bvec3", "bvec4", "double", "dvec2", "dvec3", "dvec4",
		"mat2", "mat3", "mat4", "dmat2", "dmat3", "dmat4"};
}

bool literalType(const std::string& type)
{
	if (valueTypes().contains(QString::fromStdString(type))) return true;
	for (const std::string prefix : {"mat", "dmat"})
		if (type.starts_with(prefix))
		{
			const auto dimensions = type.substr(prefix.size());
			if (dimensions.size() == 3 && dimensions[1] == 'x'
				&& dimensions[0] >= '2' && dimensions[0] <= '4' && dimensions[2] >= '2' && dimensions[2] <= '4') return true;
		}
	return false;
}

const ShaderGraphFunction* firstCallableHelper(const ShaderGraphData& graph, const std::string& current)
{
	for (const auto& candidate : graph.functions)
	{
		if (!candidate.editable || candidate.name == "main" || candidate.id == current) continue;
		if (std::ranges::count(graph.functions, candidate.name, &ShaderGraphFunction::name) != 1) continue;
		const bool hasEffects = std::ranges::any_of(graph.nodes, [&](const auto& node) {
			return node->data.function == candidate.id
				&& (node->data.kind == ShaderNodeKind::Effect
					|| (node->data.kind == ShaderNodeKind::Output && std::ranges::any_of(node->inputs,
						[](const auto& input) { return input->data.semantic != "return"; })));
		});
		if (!hasEffects) return &candidate;
	}
	return nullptr;
}

bool belongsToLoop(const ShaderGraphData& graph, const ShaderGraphLoop& loop, std::string region)
{
	std::set<std::string> visited;
	while (!region.empty() && visited.insert(region).second)
	{
		if (region == loop.bodyRegion || region == loop.headerRegion || region == loop.stepRegion) return true;
		const auto found = std::ranges::find(graph.regions, region, &ShaderGraphRegion::id);
		if (found == graph.regions.end()) break;
		region = found->parent;
	}
	return false;
}
}

ShaderComputationEditor::ShaderComputationEditor(QWidget* parent) : QWidget(parent)
{
	auto* layout = new QVBoxLayout(this);
	layout->setContentsMargins(0, 0, 0, 0);
	auto* toolbar = new QHBoxLayout();
	m_functionLabel = new QLabel(this);
	m_functions = new QComboBox(this);
	m_functions->setObjectName("shaderGraphFunctionCombo");
	m_add = new QPushButton(this);
	m_add->setObjectName("shaderGraphAddButton");
	m_remove = new QPushButton(this);
	m_remove->setObjectName("shaderGraphRemoveButton");
	m_fit = new QPushButton(this);
	toolbar->addWidget(m_functionLabel);
	toolbar->addWidget(m_functions, 1);
	toolbar->addWidget(m_add);
	toolbar->addWidget(m_remove);
	toolbar->addWidget(m_fit);
	layout->addLayout(toolbar);
	m_hint = new QLabel(this);
	m_hint->setWordWrap(true);
	m_hint->setTextFormat(Qt::PlainText);
	m_hint->setProperty("muted", true);
	layout->addWidget(m_hint);
	auto model = std::make_unique<ShaderComputationModel>();
	m_graph = model.get();
	m_canvas = new NodeEditor(std::move(model), this);
	m_canvas->setObjectName("shaderComputationCanvas");
	m_canvas->SetLabelEditingEnabled(false);
	layout->addWidget(m_canvas, 1);
	m_selectionLabel = new QLabel(this);
	m_selectionLabel->setTextFormat(Qt::PlainText);
	layout->addWidget(m_selectionLabel);
	auto* inspector = new QHBoxLayout();
	m_parameter = new QComboBox(this);
	m_parameter->setObjectName("shaderGraphParameter");
	m_value = new QComboBox(this);
	m_value->setObjectName("shaderGraphParameterValue");
	m_value->setEditable(true);
	m_apply = new QPushButton(this);
	m_apply->setObjectName("shaderGraphApplyButton");
	inspector->addWidget(m_parameter);
	inspector->addWidget(m_value, 1);
	inspector->addWidget(m_apply);
	layout->addLayout(inspector);
	auto* loopActions = new QHBoxLayout();
	m_addSlot = new QPushButton(this);
	m_addSlot->setObjectName("shaderGraphAddLoopSlot");
	m_removeSlot = new QPushButton(this);
	m_removeSlot->setObjectName("shaderGraphRemoveLoopSlot");
	m_removeZone = new QPushButton(this);
	m_removeZone->setObjectName("shaderGraphRemoveLoopZone");
	loopActions->addWidget(m_addSlot);
	loopActions->addWidget(m_removeSlot);
	loopActions->addWidget(m_removeZone);
	loopActions->addStretch();
	layout->addLayout(loopActions);
	connect(m_canvas, &NodeEditor::nodeSelected, this, [this](QtNodes::NodeId id) {
		const auto* node = m_graph->GraphNode(id);
		SelectNode(node ? node->id : std::string{});
	});
	connect(m_canvas, &NodeEditor::nodeDoubleClicked, this, [this](QtNodes::NodeId id) {
		const auto* node = m_graph->GraphNode(id);
		if (!node || node->kind != ShaderNodeKind::FunctionCall) return;
		QTimer::singleShot(0, this, [this, document = m_document, caller = node->function, callee = node->operation] {
			if (document == m_document && m_functions->currentData().toString().toStdString() == caller)
				SelectFunction(callee);
		});
	});
	connect(m_canvas, &NodeEditor::nodeMoveRequested, this, [this](QtNodes::NodeId id, QPointF position) {
		const auto* node = m_graph->GraphNode(id);
		if (!node) return;
		ShaderGraphEdit edit;
		edit.kind = ShaderGraphEditKind::Move;
		edit.node = node->id;
		edit.x = static_cast<float>(position.x());
		edit.y = static_cast<float>(position.y());
		RebuildLoopZones();
		Submit(std::move(edit));
	});
	connect(m_canvas, &NodeEditor::nodeResizeRequested, this,
		[this](QtNodes::NodeId id, int width, QPointF position, bool fromLeft) {
		const auto* node = m_graph->GraphNode(id);
		if (!node) return;
		ShaderGraphEdit edit;
		edit.kind = ShaderGraphEditKind::Resize;
		edit.node = node->id;
		edit.width = static_cast<float>(width);
		edit.moveLeft = fromLeft;
		edit.x = static_cast<float>(position.x());
		edit.y = static_cast<float>(position.y());
		RebuildLoopZones();
		Submit(std::move(edit));
	});
	connect(m_canvas, &NodeEditor::inlineDefaultRequested, this,
		[this](QtNodes::NodeId id, QtNodes::PortIndex port, const QString& value) {
			const auto* node = m_graph->GraphNode(id);
			const auto* socket = m_graph->Socket(id, QtNodes::PortType::In, port);
			if (!node || !socket) return;
			ShaderGraphEdit edit;
			edit.kind = ShaderGraphEditKind::SetDefault;
			edit.node = node->id;
			edit.input = socket->id;
			edit.value = value.toStdString();
			Submit(std::move(edit));
		});
	connect(m_canvas, &NodeEditor::connectionRequested, this, [this](QtNodes::ConnectionId link) {
		if (!m_graph->connectionPossible(link)) return;
		ShaderGraphEdit edit;
		edit.kind = ShaderGraphEditKind::Connect;
		edit.node = m_graph->GraphNode(link.inNodeId)->id;
		edit.sourceNode = m_graph->GraphNode(link.outNodeId)->id;
		edit.input = m_graph->Socket(link.inNodeId, QtNodes::PortType::In, link.inPortIndex)->id;
		edit.output = m_graph->Socket(link.outNodeId, QtNodes::PortType::Out, link.outPortIndex)->id;
		Submit(std::move(edit));
	});
	connect(m_canvas, &NodeEditor::disconnectRequested, this, [this](QtNodes::ConnectionId link) {
		if (!m_graph->detachPossible(link)) return;
		ShaderGraphEdit edit;
		edit.kind = ShaderGraphEditKind::Disconnect;
		edit.node = m_graph->GraphNode(link.inNodeId)->id;
		edit.input = m_graph->Socket(link.inNodeId, QtNodes::PortType::In, link.inPortIndex)->id;
		Submit(std::move(edit));
	});
	connect(m_functions, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this]() {
		SelectNode({});
		RebuildGraph(false);
		m_canvas->FitDocument();
	});
	connect(m_fit, &QPushButton::clicked, m_canvas, &NodeEditor::FitDocument);
	connect(m_add, &QPushButton::clicked, this, &ShaderComputationEditor::AddNode);
	connect(m_addSlot, &QPushButton::clicked, this, &ShaderComputationEditor::AddLoopSlot);
	connect(m_removeSlot, &QPushButton::clicked, this, &ShaderComputationEditor::RemoveLoopSlot);
	connect(m_removeZone, &QPushButton::clicked, this, [this] {
		const auto* loop = SelectedLoop();
		if (!loop) return;
		ShaderGraphEdit edit;
		edit.kind = ShaderGraphEditKind::RemoveLoopZone;
		edit.loopId = loop->id;
		Submit(std::move(edit));
	});
	connect(m_remove, &QPushButton::clicked, this, [this]() {
		if (!m_remove->isEnabled()) return;
		ShaderGraphEdit edit;
		edit.kind = ShaderGraphEditKind::Remove;
		edit.node = m_selected;
		Submit(std::move(edit));
	});
	auto* removeShortcut = new QShortcut(QKeySequence::Delete, m_canvas);
	removeShortcut->setContext(Qt::WidgetWithChildrenShortcut);
	connect(removeShortcut, &QShortcut::activated, m_remove, &QPushButton::click);
	auto* addShortcut = new QShortcut(QKeySequence(Qt::SHIFT | Qt::Key_A), this);
	addShortcut->setContext(Qt::WidgetWithChildrenShortcut);
	addShortcut->setAutoRepeat(false);
	connect(addShortcut, &QShortcut::activated, this, &ShaderComputationEditor::ShowAddMenu);
	connect(m_parameter, QOverload<int>::of(&QComboBox::currentIndexChanged), this, &ShaderComputationEditor::PopulateValue);
	connect(m_apply, &QPushButton::clicked, this, [this]() {
		if (!m_apply->isEnabled()) return;
		ShaderGraphEdit edit;
		const auto key = m_parameter->currentData().toString();
		edit.kind = key.startsWith("default:") ? ShaderGraphEditKind::SetDefault : ShaderGraphEditKind::SetParameter;
		edit.node = m_selected;
		edit.parameter = key.toStdString();
		if (edit.kind == ShaderGraphEditKind::SetDefault) edit.input = key.mid(8).toStdString();
		edit.value = m_value->currentText().toStdString();
		Submit(std::move(edit));
	});
	Retranslate();
	Restyle();
}

ShaderComputationEditor::~ShaderComputationEditor()
{
	for (auto* child : findChildren<QObject*>()) QObject::disconnect(child, nullptr, this, nullptr);
}

void ShaderComputationEditor::ClearDocument()
{
	m_canvas->CancelActiveGesture();
	m_document.reset();
	m_target = {};
	m_revision = -1;
	m_readOnly = true;
	m_selected.clear();
	m_error.clear();
	{
		QSignalBlocker block(m_functions);
		m_functions->clear();
	}
	RebuildGraph(true);
	SelectNode({});
}

const ShaderGraphData::NodeType* ShaderComputationEditor::SelectedNode() const
{
	return m_document ? m_document->Find(m_selected) : nullptr;
}

const ShaderGraphLoop* ShaderComputationEditor::SelectedLoop() const
{
	if (!m_document || m_selected.empty()) return nullptr;
	const auto found = std::ranges::find_if(m_document->loops, [this](const auto& loop) {
		return loop.beginNode == m_selected || loop.endNode == m_selected;
	});
	return found == m_document->loops.end() ? nullptr : &*found;
}

const ShaderGraphFunction* ShaderComputationEditor::SelectedFunction() const
{
	if (!m_document) return nullptr;
	const auto id = m_functions->currentData().toString().toStdString();
	const auto found = std::ranges::find(m_document->functions, id, &ShaderGraphFunction::id);
	return found == m_document->functions.end() ? nullptr : &*found;
}

void ShaderComputationEditor::SetDocument(const ShaderUnit& unit, const ShaderEditorTarget& target,
	ShaderType stage, int revision, bool readOnly, bool reset)
{
	m_target = target;
	m_stage = stage;
	m_revision = revision;
	m_readOnly = readOnly;
	m_document = unit.graph;
	m_error = unit.graphError;
	if (!unit.parsed.ast.error.empty()) { m_document.reset(); m_error = unit.parsed.ast.error; }
	if (reset) m_selected.clear();
	const auto previous = reset ? QString{} : m_functions->currentData().toString();
	{
		QSignalBlocker block(m_functions);
		m_functions->clear();
		if (m_document)
			for (const auto& function : m_document->functions)
			{
				auto signature = QString::fromStdString(function.id);
				signature.replace(",)", ")");
				m_functions->addItem(signature + " : " + QString::fromStdString(function.returnType),
					QString::fromStdString(function.id));
				m_functions->setItemData(m_functions->count() - 1, QString::fromStdString(function.name), Qt::UserRole + 1);
			}
		int index = m_functions->findData(previous);
		if (index < 0) index = m_functions->findData("main", Qt::UserRole + 1);
		m_functions->setCurrentIndex(index < 0 ? 0 : index);
	}
	RebuildGraph(reset);
	SelectNode(m_selected);
	if (reset) m_canvas->FitDocument();
}

void ShaderComputationEditor::SetReadOnly(bool readOnly)
{
	m_readOnly = readOnly;
	const auto* function = SelectedFunction();
	m_graph->SetEditable(!readOnly && function && function->editable);
	UpdateActions();
}

void ShaderComputationEditor::SelectFunction(const std::string& name)
{
	int index = m_functions->findData(QString::fromStdString(name));
	if (index < 0) index = m_functions->findData(QString::fromStdString(name.substr(0, name.find('('))), Qt::UserRole + 1);
	if (index >= 0) m_functions->setCurrentIndex(index);
}

void ShaderComputationEditor::SelectDeclaration(const std::string& identity)
{
	if (!m_document) return;
	const auto function = m_functions->currentData().toString().toStdString();
	const ShaderGraphData::NodeType* selected = nullptr;
	const auto matches = [&](const auto& socket) {
		const auto& semantic = socket->data.semantic;
		return semantic == identity || semantic.starts_with(identity + ".")
			|| identity.starts_with(semantic + ".");
	};
	for (const auto& node : m_document->nodes)
		if ((node->data.kind == ShaderNodeKind::Input && std::ranges::any_of(node->outputs, matches))
			|| (node->data.kind == ShaderNodeKind::Output && std::ranges::any_of(node->inputs, matches)))
		{
			selected = node.get();
			if (node->data.function == function) break;
		}
	if (!selected) return;
	SelectFunction(selected->data.function);
	SelectNode(selected->data.id);
}

void ShaderComputationEditor::RebuildGraph(bool resetLayout)
{
	const auto* function = SelectedFunction();
	m_canvas->CancelActiveGesture();
	for (auto* item : m_loopZones)
	{
		m_canvas->Scene().removeItem(item);
		delete item;
	}
	m_loopZones.clear();
	m_graph->Rebuild(m_document.get(), function ? function->id : std::string{},
		!m_readOnly && function && function->editable, m_canvas->Scene().nodeGeometry(), resetLayout);
	for (const auto id : m_graph->allNodeIds())
		if (auto* item = m_canvas->Scene().nodeGraphicsObject(id))
		{
			const auto* node = m_graph->GraphNode(id);
			item->setSelected(node && node->id == m_selected);
			if (node) item->setToolTip(ShaderNodeTitle(*node) + " : " + QString::fromStdString(node->type));
		}
	RebuildLoopZones();
	Retranslate();
}

void ShaderComputationEditor::RebuildLoopZones()
{
	for (auto* item : m_loopZones)
	{
		m_canvas->Scene().removeItem(item);
		delete item;
	}
	m_loopZones.clear();
	if (!m_document) return;
	const auto function = m_functions->currentData().toString().toStdString();
	std::map<std::string, QRectF> zoneBounds;
	std::function<QRectF(const ShaderGraphLoop&)> boundsFor = [&](const ShaderGraphLoop& loop) {
		if (const auto cached = zoneBounds.find(loop.id); cached != zoneBounds.end()) return cached->second;
		QRectF bounds;
		bool found = false;
		const auto include = [&](const QRectF& rect) {
			bounds = found ? bounds.united(rect) : rect;
			found = true;
		};
		for (const auto id : m_graph->allNodeIds())
		{
			const auto* node = m_graph->GraphNode(id);
			if (!node || (node->id != loop.beginNode && node->id != loop.endNode
				&& !belongsToLoop(*m_document, loop, node->region))) continue;
			if (const auto* card = m_canvas->Scene().nodeGraphicsObject(id)) include(card->sceneBoundingRect());
		}
		for (const auto& child : m_document->loops)
			if (child.function == function && child.id != loop.id
				&& belongsToLoop(*m_document, loop, child.parent))
				include(boundsFor(child));
		if (!found) return QRectF{};
		bounds = bounds.adjusted(-24, -52, 24, 24);
		if (bounds.width() < 360) bounds.setWidth(360);
		if (bounds.height() < 180) bounds.setHeight(180);
		zoneBounds.emplace(loop.id, bounds);
		return bounds;
	};
	for (const auto& loop : m_document->loops)
	{
		if (loop.function != function) continue;
		const QRectF bounds = boundsFor(loop);
		if (bounds.isEmpty()) continue;
		QPainterPath outline;
		outline.addRoundedRect(bounds, 12, 12);
		auto* zone = new QGraphicsPathItem(outline);
		auto fill = palette().color(QPalette::Highlight);
		fill.setAlpha(25);
		auto stroke = fill;
		stroke.setAlpha(110);
		zone->setBrush(fill);
		zone->setPen(QPen(stroke, 1.5, Qt::DashLine));
		zone->setZValue(-1000);
		zone->setAcceptedMouseButtons(Qt::NoButton);
		auto* title = new QGraphicsSimpleTextItem(zone);
		QString label = I18n::instance().translate("Loop Zone");
		if (!loop.carried.empty()) label += "  ·  " + QString::fromStdString(loop.carried.front().name);
		title->setText(label);
		title->setBrush(palette().color(QPalette::Text));
		title->setPos(bounds.left() + 14, bounds.top() + 8);
		QString condition, step;
		for (const auto& node : m_document->nodes)
		{
			if (node->data.region == loop.headerRegion) condition = ShaderNodeTitle(node->data);
			if (node->data.region == loop.stepRegion) step = ShaderNodeTitle(node->data);
		}
		if (!condition.isEmpty() || !step.isEmpty())
		{
			auto* header = new QGraphicsSimpleTextItem(zone);
			header->setText(I18n::instance().translate("Loop Header") + "  "
				+ condition.left(32) + "  ·  " + step.left(32));
			header->setBrush(palette().color(QPalette::Text));
			header->setOpacity(0.7);
			header->setPos(bounds.left() + 14, bounds.top() + 27);
		}
		m_canvas->Scene().addItem(zone);
		m_loopZones.push_back(zone);
	}
}

void ShaderComputationEditor::SelectNode(const std::string& id)
{
	m_selected = id;
	for (const auto canvasId : m_graph->allNodeIds())
		if (auto* item = m_canvas->Scene().nodeGraphicsObject(canvasId))
			item->setSelected(m_graph->GraphNode(canvasId)->id == id);
	m_updating = true;
	m_parameter->clear();
	const auto* node = SelectedNode();
	auto& i18n = I18n::instance();
	if (node)
	{
		m_selectionLabel->setText(ShaderNodeTitle(node->data));
		const auto kind = node->data.kind;
		if (kind == ShaderNodeKind::Constant)
		{
			m_parameter->addItem(i18n.translate("Value"), "value");
			m_parameter->addItem(i18n.translate("Type"), "type");
		}
		if (node->outputs.size() == 1 && !node->outputs.front()->data.effect
			&& node->data.region == "root" && kind != ShaderNodeKind::Input
			&& kind != ShaderNodeKind::Output && kind != ShaderNodeKind::Select
			&& kind != ShaderNodeKind::IfElse && kind != ShaderNodeKind::LoopBegin
			&& kind != ShaderNodeKind::LoopEnd)
			m_parameter->addItem(i18n.translate("Variable"), "variableTag");
		if (kind == ShaderNodeKind::Math || kind == ShaderNodeKind::VectorMath || kind == ShaderNodeKind::MatrixMath)
			m_parameter->addItem(i18n.translate("Operation"), "operation");
		if (kind == ShaderNodeKind::PickDimension || kind == ShaderNodeKind::ReplaceDimensions)
			m_parameter->addItem(i18n.translate("Channels"), "member");
		if (kind == ShaderNodeKind::Combine || kind == ShaderNodeKind::MakeStruct)
			m_parameter->addItem(i18n.translate("Type"), "type");
		for (const auto& input : node->inputs)
			if (!input->incoming.from && !input->data.effect && literalType(input->data.type))
				m_parameter->addItem(i18n.translate("Default") + ": " + QString::fromStdString(input->name)
					+ " (" + QString::fromStdString(input->data.type) + ")", "default:" + QString::fromStdString(input->data.id));
	}
	else m_selectionLabel->setText(i18n.translate("Select a shader node to edit"));
	m_updating = false;
	PopulateValue();
	Retranslate();
}

void ShaderComputationEditor::PopulateValue()
{
	if (m_updating) return;
	QSignalBlocker block(m_value);
	m_value->clear();
	const auto* node = SelectedNode();
	if (!node) return;
	const auto key = m_parameter->currentData().toString();
	m_value->lineEdit()->setPlaceholderText(key == "value" || key.startsWith("default:")
		? I18n::instance().translate("Scalar or comma-separated components") : QString{});
	std::string value;
	if (key == "operation") { m_value->addItems(operationChoices(node->data.kind)); value = node->data.operation; }
	else if (key == "type") { m_value->addItems(valueTypes()); value = node->data.type; }
	else if (key == "member") { m_value->addItems({"x", "y", "z", "w", "xy", "xyz", "rgb", "rgba", "bgra"}); value = node->data.member; }
	else if (key == "value") value = node->data.value;
	else if (key == "variableTag") value = node->data.variableTag;
	else if (key.startsWith("default:"))
		for (const auto& input : node->inputs)
			if (input->data.id == key.mid(8).toStdString()) value = input->data.defaultValue;
	m_value->setCurrentText(QString::fromStdString(value));
	UpdateActions();
}

void ShaderComputationEditor::Submit(ShaderGraphEdit edit)
{
	const auto* function = SelectedFunction();
	if (m_readOnly || !function || !function->editable) return;
	edit.function = function->id;
	emit editRequested({m_target, m_stage, m_revision, std::move(edit)});
}

void ShaderComputationEditor::UpdateActions()
{
	const auto* function = SelectedFunction();
	const auto* node = SelectedNode();
	const bool editable = !m_readOnly && function && function->editable;
	m_add->setEnabled(editable);
	m_remove->setEnabled(editable && node && node->data.editable && node->data.kind != ShaderNodeKind::Input
		&& node->data.kind != ShaderNodeKind::Output && node->data.kind != ShaderNodeKind::IfElse
		&& node->data.kind != ShaderNodeKind::Select && node->data.kind != ShaderNodeKind::LoopBegin
		&& node->data.kind != ShaderNodeKind::LoopEnd && node->data.kind != ShaderNodeKind::LoopContinue
		&& node->data.kind != ShaderNodeKind::LoopBreak);
	const auto* loop = SelectedLoop();
	m_addSlot->setVisible(loop != nullptr);
	m_removeSlot->setVisible(loop != nullptr);
	m_removeZone->setVisible(loop != nullptr);
	m_addSlot->setEnabled(editable && loop);
	m_removeSlot->setEnabled(editable && loop && !loop->carried.empty());
	m_removeZone->setEnabled(editable && loop);
	m_apply->setEnabled(editable && node && node->data.editable && m_parameter->count() > 0);
	m_parameter->setEnabled(m_apply->isEnabled());
	m_value->setEnabled(m_apply->isEnabled());
}

void ShaderComputationEditor::AddLoopSlot()
{
	const auto* loop = SelectedLoop();
	if (!m_addSlot->isEnabled() || !loop) return;
	bool accepted = false;
	const auto name = QInputDialog::getText(this, I18n::instance().translate("Add Carried Value"),
		I18n::instance().translate("Name"), QLineEdit::Normal, {}, &accepted).trimmed();
	if (!accepted || name.isEmpty()) return;
	const auto type = QInputDialog::getItem(this, I18n::instance().translate("Add Carried Value"),
		I18n::instance().translate("Type"), valueTypes(), 0, true, &accepted).trimmed();
	if (!accepted || type.isEmpty()) return;
	ShaderGraphEdit edit;
	edit.kind = ShaderGraphEditKind::AddLoopSlot;
	edit.loopId = loop->id;
	edit.slotName = name.toStdString();
	edit.slotType = type.toStdString();
	Submit(std::move(edit));
}

void ShaderComputationEditor::RemoveLoopSlot()
{
	const auto* loop = SelectedLoop();
	if (!m_removeSlot->isEnabled() || !loop) return;
	QStringList choices;
	for (const auto& slot : loop->carried)
		choices.append(QString::fromStdString(slot.name + " : " + slot.type));
	bool accepted = false;
	const auto choice = QInputDialog::getItem(this, I18n::instance().translate("Remove Carried Value"),
		I18n::instance().translate("Carried value"), choices, 0, false, &accepted);
	const auto index = choices.indexOf(choice);
	if (!accepted || index < 0) return;
	ShaderGraphEdit edit;
	edit.kind = ShaderGraphEditKind::RemoveLoopSlot;
	edit.loopId = loop->id;
	edit.slotId = loop->carried[static_cast<std::size_t>(index)].id;
	Submit(std::move(edit));
}

void ShaderComputationEditor::AddNode()
{
	if (!m_add->isEnabled()) return;
	const auto target = m_target;
	const int revision = m_revision;
	const auto stage = m_stage;
	const auto function = m_functions->currentData();
	auto& i18n = I18n::instance();
	QDialog dialog(this);
	dialog.setWindowTitle(i18n.translate("Add Shader Node"));
	dialog.resize(380, 440);
	auto* layout = new QVBoxLayout(&dialog);
	auto* search = new QLineEdit(&dialog);
	search->setPlaceholderText(i18n.translate("Search nodes"));
	search->setObjectName("shaderNodeSearch");
	layout->addWidget(search);
	auto* list = new QListWidget(&dialog);
	list->setObjectName("shaderNodePalette");
	const ShaderNodeKind kinds[] = {ShaderNodeKind::Constant, ShaderNodeKind::Math, ShaderNodeKind::VectorMath,
		ShaderNodeKind::MatrixMath, ShaderNodeKind::PickDimension, ShaderNodeKind::Combine,
		ShaderNodeKind::ReplaceDimensions, ShaderNodeKind::MakeStruct, ShaderNodeKind::BreakStruct,
		ShaderNodeKind::ArrayElement, ShaderNodeKind::TextureSample, ShaderNodeKind::FunctionCall};
	for (const auto kind : kinds)
	{
		auto* item = new QListWidgetItem(ShaderNodeCaption(kind), list);
		item->setData(Qt::UserRole, static_cast<int>(kind));
	}
	auto* loopItem = new QListWidgetItem(i18n.translate("Loop Zone"), list);
	loopItem->setData(Qt::UserRole, -1);
	list->setCurrentRow(0);
	layout->addWidget(list, 1);
	auto* form = new QFormLayout();
	auto* type = new QComboBox(&dialog);
	type->setEditable(true);
	type->addItems(valueTypes());
	if (m_document)
		for (const auto& declaration : m_document->declarations)
			if (!declaration.fields.empty() && type->findText(QString::fromStdString(declaration.type)) < 0)
				type->addItem(QString::fromStdString(declaration.type));
	type->setObjectName("shaderNodeType");
	auto* operation = new QComboBox(&dialog);
	operation->setEditable(true);
	operation->setObjectName("shaderNodeOperation");
	form->addRow(i18n.translate("Type"), type);
	form->addRow(i18n.translate("Operation"), operation);
	layout->addLayout(form);
	connect(list, &QListWidget::currentItemChanged, &dialog, [this, operation, type](QListWidgetItem* item) {
		operation->clear();
		if (!item) return;
		if (item->data(Qt::UserRole).toInt() < 0) return;
		const auto kind = static_cast<ShaderNodeKind>(item->data(Qt::UserRole).toInt());
		operation->addItems(operationChoices(kind));
		if (kind == ShaderNodeKind::VectorMath || kind == ShaderNodeKind::Combine) type->setCurrentText("vec3");
		else if (kind == ShaderNodeKind::MatrixMath) type->setCurrentText("mat4");
		else if (kind == ShaderNodeKind::ArrayElement || kind == ShaderNodeKind::PickDimension
			|| kind == ShaderNodeKind::ReplaceDimensions) type->setCurrentText("vec4");
		else if (kind == ShaderNodeKind::TextureSample) type->setCurrentText("sampler2D");
		else if ((kind == ShaderNodeKind::MakeStruct || kind == ShaderNodeKind::BreakStruct) && m_document)
		{
			for (const auto& declaration : m_document->declarations)
				if (!declaration.fields.empty()) { type->setCurrentText(QString::fromStdString(declaration.type)); break; }
		}
		else if (kind == ShaderNodeKind::Constant || kind == ShaderNodeKind::Math) type->setCurrentText("float");
		if (kind == ShaderNodeKind::FunctionCall && m_document)
			for (const auto& function : m_document->functions)
				if (function.name != "main" && function.id != m_functions->currentData().toString().toStdString())
					operation->addItem(QString::fromStdString(function.name));
	});
	connect(search, &QLineEdit::textChanged, &dialog, [list](const QString& query) {
		QListWidgetItem* first = nullptr;
		for (int i = 0; i < list->count(); ++i)
		{
			auto* item = list->item(i);
			item->setHidden(!item->text().contains(query, Qt::CaseInsensitive));
			if (!item->isHidden() && !first) first = item;
		}
		list->setCurrentItem(first);
	});
	auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
	buttons->button(QDialogButtonBox::Ok)->setText(i18n.translate("Add"));
	buttons->button(QDialogButtonBox::Cancel)->setText(i18n.translate("Cancel"));
	layout->addWidget(buttons);
	connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
	connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
	if (dialog.exec() != QDialog::Accepted || target != m_target || revision != m_revision
		|| stage != m_stage || function != m_functions->currentData() || !list->currentItem()) return;
	ShaderGraphEdit edit;
	if (list->currentItem()->data(Qt::UserRole).toInt() < 0)
	{
		edit.kind = ShaderGraphEditKind::AddLoopZone;
		if (const auto* loop = SelectedLoop()) edit.region = loop->bodyRegion;
		else if (const auto* selected = SelectedNode()) edit.region = selected->data.region;
		const auto center = m_canvas->mapToScene(m_canvas->viewport()->rect().center());
		edit.x = static_cast<float>(center.x());
		edit.y = static_cast<float>(center.y());
		Submit(std::move(edit));
		return;
	}
	edit.kind = ShaderGraphEditKind::Add;
	if (const auto* loop = SelectedLoop()) edit.region = loop->bodyRegion;
	else if (const auto* selected = SelectedNode()) edit.region = selected->data.region;
	edit.nodeKind = ShaderNodeKindName(static_cast<ShaderNodeKind>(list->currentItem()->data(Qt::UserRole).toInt()));
	edit.parameter = operation->currentText().toStdString();
	edit.value = type->currentText().toStdString();
	const auto center = m_canvas->mapToScene(m_canvas->viewport()->rect().center());
	edit.x = static_cast<float>(center.x());
	edit.y = static_cast<float>(center.y());
	Submit(std::move(edit));
}

void ShaderComputationEditor::ShowAddMenu()
{
	const auto* focus = QApplication::focusWidget();
	if (!m_add->isEnabled() || !isVisible() || !m_canvas->isVisible() || m_canvas->HasActiveGesture()
		|| qobject_cast<const QLineEdit*>(focus) || qobject_cast<const QPlainTextEdit*>(focus)
		|| qobject_cast<const QTextEdit*>(focus)) return;
	const auto target = m_target;
	const auto stage = m_stage;
	const auto revision = m_revision;
	const auto function = m_functions->currentData();
	auto* anchor = m_canvas->viewport();
	auto point = anchor->mapFromGlobal(QCursor::pos());
	if (!anchor->rect().contains(point)) point = anchor->rect().center();
	const auto position = m_canvas->mapToScene(point);
	auto* menu = new QMenu(this);
	menu->setObjectName("shaderGraphAddMenu");
	menu->setAttribute(Qt::WA_DeleteOnClose);
	auto* search = new QLineEdit(menu);
	search->setObjectName("shaderGraphAddSearch");
	search->setPlaceholderText(I18n::instance().translate("Search nodes"));
	auto* searchAction = new QWidgetAction(menu);
	searchAction->setDefaultWidget(search);
	menu->addAction(searchAction);
	auto* zoneAction = menu->addAction(I18n::instance().translate("Loop Zone"));
	connect(zoneAction, &QAction::triggered, this, [this, target, stage, revision, function, position] {
		if (target != m_target || stage != m_stage || revision != m_revision
			|| function != m_functions->currentData() || !m_add->isEnabled()) return;
		ShaderGraphEdit edit;
		edit.kind = ShaderGraphEditKind::AddLoopZone;
		if (const auto* loop = SelectedLoop()) edit.region = loop->bodyRegion;
		else if (const auto* selected = SelectedNode()) edit.region = selected->data.region;
		edit.x = static_cast<float>(position.x());
		edit.y = static_cast<float>(position.y());
		Submit(std::move(edit));
	});
	const ShaderNodeKind kinds[] = {ShaderNodeKind::Constant, ShaderNodeKind::Math, ShaderNodeKind::VectorMath,
		ShaderNodeKind::MatrixMath, ShaderNodeKind::PickDimension, ShaderNodeKind::Combine,
		ShaderNodeKind::ReplaceDimensions, ShaderNodeKind::MakeStruct, ShaderNodeKind::BreakStruct,
		ShaderNodeKind::ArrayElement, ShaderNodeKind::TextureSample, ShaderNodeKind::FunctionCall};
	QList<QAction*> choices{zoneAction};
	for (const auto kind : kinds)
	{
		auto* action = menu->addAction(ShaderNodeCaption(kind));
		if (kind == ShaderNodeKind::MakeStruct || kind == ShaderNodeKind::BreakStruct)
			action->setEnabled(m_document && std::ranges::any_of(m_document->declarations,
				[](const auto& declaration) { return !declaration.fields.empty(); }));
		if (kind == ShaderNodeKind::FunctionCall)
			action->setEnabled(m_document && firstCallableHelper(*m_document, function.toString().toStdString()));
		choices.append(action);
		connect(action, &QAction::triggered, this, [this, target, stage, revision, function, position, kind] {
			if (target != m_target || stage != m_stage || revision != m_revision
				|| function != m_functions->currentData() || !m_add->isEnabled()) return;
			ShaderGraphEdit edit;
			edit.kind = ShaderGraphEditKind::Add;
			if (const auto* loop = SelectedLoop()) edit.region = loop->bodyRegion;
			else if (const auto* selected = SelectedNode()) edit.region = selected->data.region;
			edit.nodeKind = ShaderNodeKindName(kind);
			edit.value = kind == ShaderNodeKind::VectorMath || kind == ShaderNodeKind::Combine ? "vec3"
				: kind == ShaderNodeKind::MatrixMath ? "mat4"
				: kind == ShaderNodeKind::PickDimension || kind == ShaderNodeKind::ReplaceDimensions
					|| kind == ShaderNodeKind::ArrayElement ? "vec4"
				: kind == ShaderNodeKind::TextureSample ? "sampler2D" : "float";
			if (kind == ShaderNodeKind::VectorMath) edit.parameter = "normalize";
			if (kind == ShaderNodeKind::MatrixMath) edit.parameter = "*";
			if (kind == ShaderNodeKind::TextureSample) edit.parameter = "texture";
			if (kind == ShaderNodeKind::MakeStruct || kind == ShaderNodeKind::BreakStruct)
				for (const auto& declaration : m_document->declarations)
					if (!declaration.fields.empty()) { edit.value = declaration.type; break; }
			if (kind == ShaderNodeKind::FunctionCall)
				if (const auto* helper = firstCallableHelper(*m_document, function.toString().toStdString()))
				{ edit.parameter = helper->name; edit.value = helper->returnType; }
			edit.x = static_cast<float>(position.x());
			edit.y = static_cast<float>(position.y());
			Submit(std::move(edit));
		});
	}
	connect(search, &QLineEdit::textChanged, menu, [choices](const QString& query) {
		for (auto* action : choices) action->setVisible(action->text().contains(query, Qt::CaseInsensitive));
	});
	connect(search, &QLineEdit::returnPressed, menu, [menu, choices] {
		for (auto* action : choices) if (action->isVisible() && action->isEnabled())
		{ action->trigger(); menu->close(); break; }
	});
	connect(m_graph, &QtNodes::AbstractGraphModel::modelReset, menu, &QMenu::close);
	menu->popup(anchor->mapToGlobal(point));
	search->setFocus();
}

void ShaderComputationEditor::Retranslate()
{
	auto& i18n = I18n::instance();
	m_apply->setText(i18n.translate("Apply"));
	m_add->setText(i18n.translate("Add"));
	m_remove->setText(i18n.translate("Remove"));
	m_fit->setText(i18n.translate("Fit"));
	m_addSlot->setText(i18n.translate("Add Carried Value"));
	m_removeSlot->setText(i18n.translate("Remove Carried Value"));
	m_removeZone->setText(i18n.translate("Remove Loop Zone"));
	m_functionLabel->setText(i18n.translate("Function:"));
	const auto* function = SelectedFunction();
	if (!m_error.empty()) m_hint->setText(QString::fromStdString(m_error));
	else if (!m_document) m_hint->setText(i18n.translate("Fix GLSL syntax in Code mode to edit the shader graph."));
	else if (function && !function->editable)
		m_hint->setText(i18n.translate("This function is preserved in Code mode.") + " " + QString::fromStdString(function->diagnostic));
	else m_hint->setText(i18n.translate("Connect typed values from inputs through computations to outputs. Right-click a connection to disconnect."));
	if (const auto* node = SelectedNode(); node && m_error.empty() && function && function->editable)
		if (std::ranges::any_of(node->inputs, [](const auto& input) {
			return !input->incoming.from && !input->data.effect && !literalType(input->data.type);
		}))
			m_hint->setText(m_hint->text() + '\n'
				+ i18n.translate("Connect struct, array and resource inputs from other nodes."));
	if (!SelectedNode()) m_selectionLabel->setText(i18n.translate("Select a shader node to edit"));
	UpdateActions();
}

void ShaderComputationEditor::Restyle()
{
	setStyleSheet(LoadStyleSheet(":/qml/shader_editor.qss", palette()));
	RebuildLoopZones();
	m_canvas->resetCachedContent();
	m_canvas->scene()->update();
	m_canvas->viewport()->update();
}

} // namespace neurus
