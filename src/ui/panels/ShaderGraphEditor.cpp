#include "ui/panels/ShaderGraphEditor.hpp"

#include "asset/data/RenderGraphData.hpp"
#include "editor/contexts/RenderGraphView.hpp"
#include "ui/Icons.hpp"
#include "ui/items/NodeEditor.hpp"
#include "ui/panels/RenderGraphCanvasModel.hpp"
#include "ui/utils/I18n.hpp"
#include "ui/utils/StyleSheet.hpp"
#include "ui/utils/Theme.hpp"

#include <QtNodes/BasicGraphicsScene>
#include <QtNodes/internal/NodeGraphicsObject.hpp>

#include <QApplication>
#include <QCursor>
#include <QLabel>
#include <QInputDialog>
#include <QLineEdit>
#include <QMenu>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QShortcut>
#include <QTextEdit>
#include <QVBoxLayout>

namespace neurus {

ShaderGraphEditor::ShaderGraphEditor(QWidget* parent)
	: UIPanel(kType, nullptr, parent)
{
	setFocusPolicy(Qt::StrongFocus);
	auto model = std::make_unique<RenderGraphCanvasModel>();
	m_model = model.get();
	m_canvas = new NodeEditor(std::move(model), this);
	m_canvas->setObjectName("renderGraphCanvas");
	m_create = new QPushButton(this);
	m_create->setObjectName("createRenderGraphButton");
	m_create->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
	m_diagnostics = new QLabel(this);
	m_diagnostics->setObjectName("renderGraphDiagnostics");
	m_diagnostics->setTextFormat(Qt::PlainText);
	m_diagnostics->setWordWrap(true);

	auto* layout = new QVBoxLayout(this);
	layout->setContentsMargins(UiMetrics::PANEL_MARGIN, UiMetrics::PANEL_MARGIN,
		UiMetrics::PANEL_MARGIN, UiMetrics::PANEL_MARGIN);
	layout->setSpacing(UiMetrics::SPACING);
	layout->addWidget(m_create);
	layout->addWidget(m_diagnostics);
	layout->addWidget(m_canvas, 1);
	layout->setAlignment(Qt::AlignTop);
	m_create->setEnabled(false);
	m_canvas->hide();
	m_diagnostics->hide();
	Restyle();
	connect(m_create, &QPushButton::clicked, this, [this] {
		if (m_projectEpoch && !m_graphUid)
			emit createRequested(editor::intent::CreateGraphDocument{*m_projectEpoch});
	});
	auto* addShortcut = new QShortcut(QKeySequence(Qt::SHIFT | Qt::Key_A), this);
	addShortcut->setContext(Qt::WidgetWithChildrenShortcut);
	addShortcut->setAutoRepeat(false);
	connect(addShortcut, &QShortcut::activated, this, &ShaderGraphEditor::ShowAddMenu);
	connect(m_canvas, &NodeEditor::nodeSelected, this, [this](QtNodes::NodeId id) {
		const auto name = id == QtNodes::InvalidNodeId ? QString{} : m_model->Name(id);
		emit selectionRequested({DocumentTarget(), name.toStdString()});
	});
	connect(m_canvas, &NodeEditor::nodeMoveRequested, this, [this](QtNodes::NodeId id, QPointF position) {
		emit nodeMoveRequested({DocumentTarget(), m_model->Name(id).toStdString(),
		                      static_cast<float>(position.x()), static_cast<float>(position.y())});
	});
	connect(m_canvas, &NodeEditor::nodeResizeRequested, this, [this](QtNodes::NodeId id, int width, QPointF position, bool) {
		emit nodeResizeRequested({DocumentTarget(), m_model->Name(id).toStdString(),
			static_cast<float>(width), static_cast<float>(position.x())});
	});
	connect(m_canvas, &NodeEditor::connectionRequested, this, [this](QtNodes::ConnectionId link) {
		emit connectionRequested({DocumentTarget(),
		    m_model->Endpoint(link.inNodeId, QtNodes::PortType::In, link.inPortIndex),
		    m_model->Endpoint(link.outNodeId, QtNodes::PortType::Out, link.outPortIndex)});
	});
	connect(m_canvas, &NodeEditor::disconnectRequested, this, [this](QtNodes::ConnectionId link) {
		emit connectionRequested({DocumentTarget(),
		    m_model->Endpoint(link.inNodeId, QtNodes::PortType::In, link.inPortIndex), std::nullopt});
	});
	connect(m_canvas, &NodeEditor::renameRequested, this,
	        [this](QtNodes::NodeId id, QtNodes::PortType side, QtNodes::PortIndex index, bool reset) {
		const auto target = DocumentTarget();
		GraphAliasTarget item{m_model->Name(id).toStdString(), std::nullopt, {}};
		if (side != QtNodes::PortType::None)
		{
			item.direction = side == QtNodes::PortType::In ? PortDirection::Input : PortDirection::Output;
			item.port = m_model->Endpoint(id, side, index).port;
		}
		if (reset)
		{
			emit aliasRequested({target, item, {}});
			return;
		}
		const auto original = QString::fromStdString(item.direction ? item.port : item.node);
		const auto& alias = m_model->Alias(id, side, index);
		auto* dialog = new QInputDialog(this);
		dialog->setAttribute(Qt::WA_DeleteOnClose);
		dialog->setWindowTitle(I18n::instance().translate("Rename Display Label"));
		dialog->setLabelText(I18n::instance().translate("Display name (original: %1)").arg(original));
		dialog->setTextValue(alias.isEmpty() ? original : alias);
		connect(dialog, &QInputDialog::textValueSelected, this, [this, target, item, original](const QString& value) {
			const auto alias = value.trimmed();
			emit aliasRequested({target, item, alias == original ? std::string{} : alias.toStdString()});
		});
		connect(m_model, &QtNodes::AbstractGraphModel::modelReset, dialog, &QDialog::reject);
		dialog->open();
	});
	Retranslate();
}

GraphDocumentTarget ShaderGraphEditor::DocumentTarget() const
{
	return {m_projectEpoch.value(), m_graphUid.value_or(0), m_revision};
}

void ShaderGraphEditor::ShowAddMenu()
{
	const auto* focus = QApplication::focusWidget();
	if (!m_projectEpoch || m_canvas->HasActiveGesture()
	    || qobject_cast<const QLineEdit*>(focus) || qobject_cast<const QPlainTextEdit*>(focus)
	    || qobject_cast<const QTextEdit*>(focus))
		return;
	const auto target = DocumentTarget();
	const auto* anchor = m_canvas->isVisible() ? m_canvas->viewport() : this;
	auto point = anchor->mapFromGlobal(QCursor::pos());
	if (!anchor->rect().contains(point))
		point = anchor->rect().center();
	const auto position = m_canvas->isVisible() ? m_canvas->mapToScene(point) : QPointF{};
	auto* menu = new QMenu(this);
	menu->setObjectName("renderGraphAddMenu");
	menu->setAttribute(Qt::WA_DeleteOnClose);
	auto* empty = menu->addAction(I18n::instance().translate("Empty Pass"));
	connect(empty, &QAction::triggered, this, [this, target, position] {
		emit nodeAddRequested({target, static_cast<float>(position.x()), static_cast<float>(position.y())});
	});
	auto* camera = menu->addAction(Icons::GetIcon("scene:camera"), I18n::instance().translate("Camera"));
	connect(camera, &QAction::triggered, this, [this, target, position] {
		emit nodeAddRequested({target, static_cast<float>(position.x()), static_cast<float>(position.y()), "Camera"});
	});
	connect(m_model, &QtNodes::AbstractGraphModel::modelReset, menu, &QMenu::close);
	auto* plugins = menu->addMenu(I18n::instance().translate("Plugins"));
	auto* graphs = menu->addMenu(I18n::instance().translate("Apply Render Graph"));
	for (const auto& owner : m_plugins.plugins)
	{
		if (!owner.activeEnabled || !m_plugins.generation) continue;
		QMenu* passesMenu = nullptr;
		QMenu* graphsMenu = nullptr;
		for (const auto& item : owner.exports)
		{
			// Export IDs are already qualified; Editor resolves their source and UID.
			const auto& id = item.id;
			const auto label = QString::fromStdString(id.substr(owner.nameSpace.size() + 1));
			const auto generation = m_plugins.generation;
			if (item.type == "neurus::RenderGraphNodeData")
			{
				if (!passesMenu) passesMenu = plugins->addMenu(QString::fromStdString(owner.nameSpace));
				connect(passesMenu->addAction(label), &QAction::triggered, this,
					[this, target, position, id, generation] {
						if (m_projectEpoch != target.projectEpoch || m_graphUid.value_or(0) != target.graphUid
						    || m_plugins.generation != generation) return;
						emit templateAddRequested({target, id, {}, generation,
							static_cast<float>(position.x()), static_cast<float>(position.y())});
					});
			}
			else if (item.type == "neurus::RenderGraphData")
			{
				if (!graphsMenu) graphsMenu = graphs->addMenu(QString::fromStdString(owner.nameSpace));
				connect(graphsMenu->addAction(label), &QAction::triggered, this,
					[this, target, id, generation] {
						if (m_projectEpoch != target.projectEpoch || m_graphUid.value_or(0) != target.graphUid
						    || m_plugins.generation != generation) return;
						emit templateApplyRequested({target, id, generation});
					});
			}
		}
	}
	plugins->setEnabled(!plugins->isEmpty());
	graphs->setEnabled(!graphs->isEmpty());
	menu->popup(anchor->mapToGlobal(point));
}

void ShaderGraphEditor::Refresh(const UIContext& context)
{
	if (context.documentPlugins && (context.documentPlugins->generation != m_plugins.generation
	                                || context.documentPlugins->diagnostic != m_plugins.diagnostic))
	{
		if (auto* menu = findChild<QMenu*>("renderGraphAddMenu")) menu->close();
		m_plugins = *context.documentPlugins;
	}
	const auto& view = context.renderGraph;
	const auto uid = view.graph ? std::optional(view.graph->GetObjectID()) : std::nullopt;
	const bool sameDocument = m_projectEpoch == view.projectEpoch && m_graphUid == uid;
	if (!sameDocument)
		if (auto* menu = findChild<QMenu*>("renderGraphAddMenu")) menu->close();
	if (sameDocument && view.graph)
		for (auto id : m_model->allNodeIds())
			m_canvas->Scene().nodeGraphicsObject(id)->setSelected(
				view.graph->selections.IsSelected(m_model->Name(id).toStdString()));
	if (sameDocument && m_revision == view.revision && !m_retranslate)
		return;
	// A consecutive layout edit preserves card identities, selection and wire
	// graphics, including the preview already shown at the drop position.
	if (sameDocument && view.graph && view.layoutOnly && view.revision == m_revision + 1 && !m_retranslate)
	{
		m_revision = view.revision;
		m_model->RefreshLayout(*view.graph);
		for (auto id : m_model->allNodeIds())
		{
			auto* card = m_canvas->Scene().nodeGraphicsObject(id);
			card->setGeometryChanged();
			card->moveConnections();
			card->update();
		}
		return;
	}
	m_projectEpoch = view.projectEpoch;
	m_graphUid = uid;
	m_revision = view.revision;
	m_retranslate = false;
	const bool authored = uid.has_value();
	layout()->setAlignment(authored ? Qt::Alignment{} : Qt::AlignTop);
	m_create->setVisible(!authored);
	m_create->setEnabled(!authored);
	m_canvas->setVisible(authored);
	m_diagnostics->hide();

	auto& scene = m_canvas->Scene();
	auto lines = m_model->Rebuild(view, scene.nodeGeometry());
	if (!view.editError.empty())
		lines.prepend(QString::fromUtf8(view.editError.data(), static_cast<qsizetype>(view.editError.size())));
	if (!authored)
	{
		m_diagnostics->setText(lines.join('\n'));
		m_diagnostics->setVisible(!lines.isEmpty());
		return;
	}
	for (auto id : m_model->allNodeIds())
	{
		auto* item = scene.nodeGraphicsObject(id);
		// The locked Scene Outputs card also moves when the diagram's bounds change.
		item->setFlag(QGraphicsItem::ItemSendsScenePositionChanges, true);
		const auto& name = m_model->Name(id);
		item->setData(0, name);
		item->setSelected(view.graph->selections.IsSelected(name.toStdString()));
		item->setToolTip(m_model->nodeData(id, QtNodes::NodeRole::Type).toString().toHtmlEscaped());
		if (!m_model->IsActive(id))
			item->setOpacity(0.72);
	}
	m_diagnostics->setText(lines.join('\n'));
	m_diagnostics->setVisible(!lines.isEmpty());
	if (!sameDocument)
		m_canvas->FitDocument();
}

void ShaderGraphEditor::Restyle()
{
	setStyleSheet(LoadStyleSheet(":/qml/shader_editor.qss", palette()));
	m_canvas->resetCachedContent();
	m_canvas->scene()->update();
	m_canvas->viewport()->update();
}

void ShaderGraphEditor::Retranslate()
{
	m_create->setText(I18n::instance().translate("Create Render Graph"));
	m_retranslate = true;
}

} // namespace neurus
