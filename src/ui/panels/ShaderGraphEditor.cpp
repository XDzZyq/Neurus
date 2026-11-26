#include "ui/panels/ShaderGraphEditor.hpp"

#include "asset/data/RenderGraphData.hpp"
#include "editor/RenderGraphView.hpp"
#include "ui/items/NodeEditor.hpp"
#include "ui/panels/RenderGraphCanvasModel.hpp"
#include "ui/utils/I18n.hpp"

#include <QtNodes/BasicGraphicsScene>
#include <QtNodes/internal/NodeGraphicsObject.hpp>

#include <QFile>
#include <QLabel>
#include <QPushButton>
#include <QSet>
#include <QVBoxLayout>

namespace neurus {

ShaderGraphEditor::ShaderGraphEditor(QWidget* parent)
	: UIPanel(kType, nullptr, parent)
{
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
	layout->setContentsMargins(4, 4, 4, 4);
	layout->setSpacing(4);
	layout->addWidget(m_create);
	layout->addWidget(m_diagnostics);
	layout->addWidget(m_canvas, 1);
	layout->setAlignment(Qt::AlignTop);
	m_create->setEnabled(false);
	m_canvas->hide();
	m_diagnostics->hide();
	QFile style(":/qml/shader_editor.qss");
	if (style.open(QIODevice::ReadOnly | QIODevice::Text))
		setStyleSheet(QString::fromUtf8(style.readAll()));
	connect(m_create, &QPushButton::clicked, this, [this] {
		if (m_projectEpoch && !m_graphUid)
			emit createRequested(GraphDocumentCreateRequested{*m_projectEpoch});
	});
	Retranslate();
}

void ShaderGraphEditor::Refresh(const UIContext& context)
{
	const auto& view = context.renderGraph;
	const auto uid = view.graph ? std::optional(view.graph->GetObjectID()) : std::nullopt;
	const bool sameDocument = m_projectEpoch == view.projectEpoch && m_graphUid == uid;
	if (sameDocument && m_revision == view.revision && !m_retranslate)
		return;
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
	QSet<QString> selected;
	if (sameDocument)
		for (auto* item : scene.selectedItems())
			selected.insert(item->data(0).toString());
	const auto lines = m_model->Rebuild(view, scene.nodeGeometry());
	if (!authored)
		return;
	for (auto id : m_model->allNodeIds())
	{
		auto* item = scene.nodeGraphicsObject(id);
		const auto& name = m_model->Name(id);
		item->setData(0, name);
		item->setSelected(selected.contains(name));
		item->setFlag(QGraphicsItem::ItemIsMovable, false);
		item->setToolTip(m_model->nodeData(id, QtNodes::NodeRole::Type).toString().toHtmlEscaped());
		if (!m_model->IsActive(id))
			item->setOpacity(0.55);
	}
	m_diagnostics->setText(lines.join('\n'));
	m_diagnostics->setVisible(!lines.isEmpty());
	if (!sameDocument)
		m_canvas->FitDocument();
}

void ShaderGraphEditor::Retranslate()
{
	m_create->setText(I18n::instance().translate("Create Render Graph"));
	m_retranslate = true;
}

} // namespace neurus
