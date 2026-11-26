#include "ui/items/NodeEditor.hpp"

#include <QtNodes/BasicGraphicsScene>
#include <QtNodes/NodeData>
#include <QtNodes/internal/NodeGraphicsObject.hpp>

#include <QContextMenuEvent>
#include <QMouseEvent>
#include <QToolTip>

namespace neurus {

using namespace QtNodes;

NodeEditor::NodeEditor(std::unique_ptr<AbstractGraphModel> model, QWidget* parent)
	: GraphicsView(parent), m_model(std::move(model)), m_scene(std::make_unique<BasicGraphicsScene>(*m_model))
{
	// Inspection uses the host's project shortcuts and a scene without local edit actions.
	QGraphicsView::setScene(m_scene.get());
	setInteractive(false);
}

NodeEditor::~NodeEditor() = default;

void NodeEditor::FitDocument()
{
	m_fitOnShow = !isVisible();
	if (!m_fitOnShow)
		fitInView(m_scene->itemsBoundingRect().adjusted(-24, -24, 24, 24), Qt::KeepAspectRatio);
}

void NodeEditor::showEvent(QShowEvent* event)
{
	QGraphicsView::showEvent(event);
	if (m_fitOnShow)
		FitDocument();
}

void NodeEditor::mousePressEvent(QMouseEvent* event)
{
	if (event->button() == Qt::LeftButton)
	{
		m_scene->clearSelection();
		if (auto* item = qgraphicsitem_cast<NodeGraphicsObject*>(itemAt(event->pos())))
			item->setSelected(true);
	}
	QGraphicsView::mousePressEvent(event);
}

void NodeEditor::contextMenuEvent(QContextMenuEvent* event)
{
	const auto* node = qgraphicsitem_cast<NodeGraphicsObject*>(itemAt(event->pos()));
	if (!node)
		return;
	const auto id = node->nodeId();
	const auto pos = node->mapFromScene(mapToScene(event->pos()));
	const auto& geometry = m_scene->nodeGeometry();
	for (auto side : {PortType::In, PortType::Out})
	{
		const auto count = m_model->nodeData(id, side == PortType::In ? NodeRole::InPortCount : NodeRole::OutPortCount);
		const auto hit = geometry.checkPortHit(id, side, pos);
		for (PortIndex i = 0; i < count.toUInt(); ++i)
		{
			const auto type = m_model->portData(id, side, i, PortRole::DataType).value<NodeDataType>();
			const QString caption = m_model->portData(id, side, i, PortRole::CaptionVisible).toBool()
				? m_model->portData(id, side, i, PortRole::Caption).toString() : type.name;
			const auto bounds = fontMetrics().boundingRect(caption)
			                        .translated(geometry.portTextPosition(id, side, i).toPoint());
			if (hit != i && !bounds.contains(pos.toPoint()))
				continue;
			QString info = caption;
			if (!type.name.isEmpty() && type.name != caption)
				info += "  (" + type.name + ")";
			QToolTip::showText(event->globalPos(), info.toHtmlEscaped(), this);
			event->accept();
			return;
		}
	}
}

} // namespace neurus
