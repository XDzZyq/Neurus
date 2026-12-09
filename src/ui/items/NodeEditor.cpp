#include "ui/items/NodeEditor.hpp"
#include "ui/items/NodeEditorStyle.hpp"
#include "ui/models/ShaderComputationModel.hpp"
#include "ui/utils/I18n.hpp"
#include "ui/utils/Theme.hpp"

#include <QtNodes/BasicGraphicsScene>
#include <QtNodes/NodeData>
#include <QtNodes/internal/NodeGraphicsObject.hpp>

#include <QApplication>
#include <QContextMenuEvent>
#include <QFontMetricsF>
#include <QImage>
#include <QMenu>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QScrollBar>
#include <QWheelEvent>

#include <algorithm>
#include <cmath>
#include <utility>
#include <vector>

namespace neurus {

using namespace QtNodes;

NodeEditor::NodeEditor(std::unique_ptr<AbstractGraphModel> model, QWidget* parent)
	: GraphicsView(parent), m_model(std::move(model)), m_scene(std::make_unique<BasicGraphicsScene>(*m_model))
{
	// The host owns history. QtNodes' scene-local edit actions would apply gestures twice.
	QGraphicsView::setScene(m_scene.get());
	setInteractive(false);
	setDragMode(QGraphicsView::NoDrag);
	viewport()->setCursor(Qt::ArrowCursor);
	setTransformationAnchor(QGraphicsView::NoAnchor);
	ApplyPalette();
	node_editor_style::InstallPainters(*m_scene, *this);
	connect(m_scene.get(), &QGraphicsScene::selectionChanged, this, [this] { viewport()->update(); });
	connect(m_model.get(), &AbstractGraphModel::modelReset, this, &NodeEditor::EndGesture);
}

NodeEditor::~NodeEditor() = default;

void NodeEditor::ApplyPalette()
{
	const auto colors = ColorsFor(palette());
	m_canvasBackground = colors.nodeCanvas;
	m_nodeBackground = colors.nodeBackground;
	m_nodeHeader = colors.nodeHeader;
	m_inkColor = colors.nodeInk;
	m_accentColor = colors.nodeAccent;
	m_accentText = colors.accentText;
	m_gridColor = colors.nodeGrid;
	m_mutedText = colors.nodeMuted;
	m_shadowColor = colors.nodeShadow;
	m_imageColor = colors.portImage;
	m_arrayColor = colors.portArray;
	m_cubeColor = colors.portCube;
	m_vector2Color = colors.portVector2;
	m_vector3Color = colors.portVector3;
	m_vector4Color = colors.portVector4;
	m_scalarColor = colors.portScalar;
	m_integerColor = colors.portInteger;
	m_depthColor = colors.portDepth;
	m_logicalColor = colors.portLogical;
}

void NodeEditor::changeEvent(QEvent* event)
{
	GraphicsView::changeEvent(event);
	if (event->type() == QEvent::PaletteChange)
		ApplyPalette();
	if (event->type() == QEvent::PaletteChange || event->type() == QEvent::StyleChange)
	{
		resetCachedContent();
		if (m_scene)
			m_scene->update();
		viewport()->update();
	}
}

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

void NodeEditor::wheelEvent(QWheelEvent* event)
{
	const int delta = event->angleDelta().y() ? event->angleDelta().y() : event->pixelDelta().y();
	if (delta == 0)
	{
		event->ignore();
		return;
	}
	const QPoint cursor = event->position().toPoint();
	const QPointF anchor = mapToScene(cursor);
	const qreal current = transform().m11();
	const qreal next = std::clamp(current * std::pow(1.2, delta / 120.0),
	                              std::min(0.05, current), std::max(4.0, current));
	if (next != current)
	{
		scale(next / current, next / current);
		const QPoint drift = mapFromScene(anchor) - cursor;
		horizontalScrollBar()->setValue(horizontalScrollBar()->value() + drift.x());
		verticalScrollBar()->setValue(verticalScrollBar()->value() + drift.y());
		emit scaleChanged(next);
	}
	event->accept();
}

NodeGraphicsObject* NodeEditor::NodeAt(QPoint pos) const
{
	for (auto* item : items(pos))
		if (auto* node = qgraphicsitem_cast<NodeGraphicsObject*>(item))
			return node;
	return nullptr;
}

QString NodeEditor::SocketCaption(Socket socket) const
{
	if (m_model->portData(socket.node, socket.side, socket.index, PortRole::CaptionVisible).toBool())
		return m_model->portData(socket.node, socket.side, socket.index, PortRole::Caption).toString();
	return m_model->portData(socket.node, socket.side, socket.index, PortRole::DataType).value<NodeDataType>().name;
}

std::optional<NodeEditor::Socket> NodeEditor::SocketAt(QPoint viewportPos) const
{
	const auto* node = NodeAt(viewportPos);
	if (!node)
		return {};
	const auto id = node->nodeId();
	const auto pos = node->mapFromScene(mapToScene(viewportPos));
	const auto& geometry = m_scene->nodeGeometry();
	const auto* shader = dynamic_cast<const ShaderComputationModel*>(m_model.get());
	for (auto side : {PortType::In, PortType::Out})
	{
		const auto count = m_model->nodeData(id, side == PortType::In ? NodeRole::InPortCount : NodeRole::OutPortCount);
		const auto hit = geometry.checkPortHit(id, side, pos);
		if (hit != InvalidPortIndex)
		{
			if (shader && side == PortType::Out && shader->IsGroupHeaderSocket(id, hit)) return {};
			return Socket{id, side, hit};
		}
		for (PortIndex i = 0; i < count.toUInt(); ++i)
		{
			if (shader && side == PortType::Out && shader->IsGroupHeaderSocket(id, i)) continue;
			const Socket socket{id, side, i};
			const auto bounds = fontMetrics().boundingRect(SocketCaption(socket))
			                        .translated(geometry.portTextPosition(id, side, i).toPoint());
			if (bounds.contains(pos.toPoint()))
				return socket;
		}
	}
	return {};
}

std::optional<NodeEditor::Socket> NodeEditor::InlineSliderAt(QPoint viewportPos) const
{
	const auto* shader = dynamic_cast<const ShaderComputationModel*>(m_model.get());
	const auto* node = NodeAt(viewportPos);
	if (!shader || !shader->Editable() || !node) return {};
	const auto id = node->nodeId();
	const auto local = node->mapFromScene(mapToScene(viewportPos));
	for (PortIndex index = 0; index < m_model->nodeData(id, NodeRole::InPortCount).toUInt(); ++index)
		if (shader->InlineSliderRect(id, index, m_scene->nodeGeometry(), QFontMetricsF(font()))
			.adjusted(-3, -5, 3, 5).contains(local))
			return Socket{id, PortType::In, index};
	return {};
}

std::optional<std::pair<NodeGraphicsObject*, bool>> NodeEditor::WidthEdgeAt(QPoint viewportPos) const
{
	const auto* shader = dynamic_cast<const ShaderComputationModel*>(m_model.get());
	auto* node = NodeAt(viewportPos);
	if (!node || (shader && !shader->Editable())
	    || m_model->nodeFlags(node->nodeId()).testFlag(NodeFlag::Locked)
	    || SocketAt(viewportPos) || InlineSliderAt(viewportPos)) return {};
	const auto local = node->mapFromScene(mapToScene(viewportPos));
	const auto size = m_model->nodeData(node->nodeId(), NodeRole::Size).toSize();
	if (local.y() < 4 || local.y() > size.height() - 4) return {};
	constexpr qreal edge = 6;
	if (local.x() >= 0 && local.x() <= edge) return std::pair{node, true};
	if (local.x() >= size.width() - edge && local.x() <= size.width()) return std::pair{node, false};
	return {};
}

int NodeEditor::PreviewWidth(NodeGraphicsObject* node, int width)
{
	if (!node) return 0;
	node->setGeometryChanged();
	auto size = m_model->nodeData(node->nodeId(), NodeRole::Size).toSize();
	size.setWidth(std::clamp(width, 80, 1200));
	// QSizeF distinguishes a gesture preview from QtNodes' QSize measurement.
	if (!m_model->setNodeData(node->nodeId(), NodeRole::Size, QVariant::fromValue(QSizeF(size)))) return 0;
	const int actual = m_model->nodeData(node->nodeId(), NodeRole::Size).toSize().width();
	node->moveConnections();
	node->update();
	return actual;
}

QString NodeEditor::InlineSliderValue(QPoint viewportPos) const
{
	const auto* shader = dynamic_cast<const ShaderComputationModel*>(m_model.get());
	const auto* node = m_scene->nodeGraphicsObject(m_slider->node);
	const auto local = node->mapFromScene(mapToScene(viewportPos));
	const auto track = shader->InlineSliderRect(m_slider->node, m_slider->index,
		m_scene->nodeGeometry(), QFontMetricsF(font()));
	const auto [minimum, maximum] = shader->InlineSliderBounds(m_slider->node, m_slider->index);
	const double fraction = std::clamp((local.x() - track.left()) / track.width(), 0.0, 1.0);
	const double value = minimum + (maximum - minimum) * fraction;
	const auto* socket = shader->Socket(m_slider->node, PortType::In, m_slider->index);
	if (socket->type == "int" || socket->type == "uint") return QString::number(std::llround(value));
	return QString::number(value, 'f', 3);
}

QPointF NodeEditor::SocketPosition(Socket s) const
{
	const auto* node = m_scene->nodeGraphicsObject(s.node);
	return node->mapToScene(m_scene->nodeGeometry().portPosition(s.node, s.side, s.index));
}

std::optional<ConnectionId> NodeEditor::DropConnection(QPoint pos) const
{
	const auto target = SocketAt(pos);
	if (!target || target->side == m_wire->side)
		return {};
	const auto& out = m_wire->side == PortType::Out ? *m_wire : *target;
	const auto& in = m_wire->side == PortType::In ? *m_wire : *target;
	const ConnectionId link{out.node, out.index, in.node, in.index};
	if (m_model->connectionExists(link) || !m_model->connectionPossible(link))
		return {};
	return link;
}

void NodeEditor::mousePressEvent(QMouseEvent* event)
{
	if (HasActiveGesture())
	{
		event->accept();
		return;
	}
	if (event->button() == Qt::MiddleButton)
	{
		m_panning = true;
		m_lastPanPosition = event->pos();
		viewport()->setCursor(Qt::ClosedHandCursor);
		CapturePointer();
		event->accept();
		return;
	}
	if (event->button() == Qt::LeftButton)
	{
		if (const auto edge = WidthEdgeAt(event->pos()))
		{
			auto* node = edge->first;
			m_resizing = node;
			m_resizeFromLeft = edge->second;
			m_resizeOriginWidth = m_model->nodeData(node->nodeId(), NodeRole::Size).toSize().width();
			m_resizePressSceneX = mapToScene(event->pos()).x();
			m_resizeOriginPosition = node->pos();
			m_scene->clearSelection();
			node->setSelected(true);
			emit nodeSelected(node->nodeId());
			viewport()->setCursor(Qt::SizeHorCursor);
			CapturePointer();
			event->accept();
			return;
		}
		if (const auto slider = InlineSliderAt(event->pos()))
		{
			m_slider = slider;
			auto* shader = dynamic_cast<ShaderComputationModel*>(m_model.get());
			m_sliderOriginal = shader->Socket(slider->node, PortType::In, slider->index)->defaultValue;
			m_sliderPreview = QString::fromStdString(m_sliderOriginal);
			if (auto* item = m_scene->nodeGraphicsObject(slider->node))
			{
				m_scene->clearSelection();
				item->setSelected(true);
				emit nodeSelected(slider->node);
			}
			CapturePointer();
			event->accept();
			return;
		}
		m_pressPosition = event->pos();
		m_scene->clearSelection();
		if (auto* node = NodeAt(event->pos()))
		{
			node->setSelected(true);
			emit nodeSelected(node->nodeId());
			m_wire = SocketAt(event->pos());
			if (m_wire)
				m_wireEnd = SocketPosition(*m_wire);
			else if (!m_model->nodeFlags(node->nodeId()).testFlag(NodeFlag::Locked))
			{
				m_moving = node;
				m_moveOrigin = node->pos();
				m_nodeGrip = mapToScene(event->pos()) - m_moveOrigin;
			}
			if (m_moving || m_wire)
				CapturePointer();
		}
		else
			emit nodeSelected(InvalidNodeId);
		event->accept();
		return;
	}
	QGraphicsView::mousePressEvent(event);
}

void NodeEditor::mouseDoubleClickEvent(QMouseEvent* event)
{
	if (event->button() == Qt::LeftButton && !HasActiveGesture())
	{
		const auto point = event->pos();
		if (const auto* node = NodeAt(point); node && !SocketAt(point)
			&& !InlineSliderAt(point) && !WidthEdgeAt(point))
		{
			event->accept();
			emit nodeDoubleClicked(node->nodeId());
			return;
		}
	}
	QGraphicsView::mouseDoubleClickEvent(event);
}

void NodeEditor::mouseMoveEvent(QMouseEvent* event)
{
	if (m_resizing)
	{
		const auto delta = mapToScene(event->pos()).x() - m_resizePressSceneX;
		const int desired = m_resizeOriginWidth + static_cast<int>(std::lround(m_resizeFromLeft ? -delta : delta));
		const int actual = PreviewWidth(m_resizing, desired);
		if (m_resizeFromLeft) m_resizing->setPos(m_resizeOriginPosition + QPointF(m_resizeOriginWidth - actual, 0));
	}
	else if (m_slider)
	{
		m_sliderPreview = InlineSliderValue(event->pos());
		dynamic_cast<ShaderComputationModel*>(m_model.get())->PreviewInlineSlider(
			m_slider->node, m_slider->index, m_sliderPreview.toStdString());
		if (auto* item = m_scene->nodeGraphicsObject(m_slider->node)) item->update();
	}
	else if (m_panning)
	{
		const QPoint delta = event->pos() - m_lastPanPosition;
		m_lastPanPosition = event->pos();
		horizontalScrollBar()->setValue(horizontalScrollBar()->value() - delta.x());
		verticalScrollBar()->setValue(verticalScrollBar()->value() - delta.y());
	}
	else if (m_wire)
	{
		const auto target = SocketAt(event->pos());
		m_wireEnd = target && target->side != m_wire->side ? SocketPosition(*target) : mapToScene(event->pos());
		viewport()->update();
	}
	else if (m_moving)
	{
		m_moving->setPos(mapToScene(event->pos()) - m_nodeGrip);
	}
	else
	{
		QGraphicsView::mouseMoveEvent(event);
		viewport()->setCursor(WidthEdgeAt(event->pos()) ? Qt::SizeHorCursor : Qt::ArrowCursor);
		return;
	}
	event->accept();
}

void NodeEditor::mouseReleaseEvent(QMouseEvent* event)
{
	if (event->button() == Qt::LeftButton && m_resizing)
	{
		const auto id = m_resizing->nodeId();
		const auto width = m_model->nodeData(id, NodeRole::Size).toSize().width();
		const auto position = m_resizing->pos();
		const auto original = m_resizeOriginWidth;
		const bool fromLeft = m_resizeFromLeft;
		EndGesture();
		if (width != original) emit nodeResizeRequested(id, width, position, fromLeft);
	}
	else if (event->button() == Qt::LeftButton && m_slider)
	{
		const auto slider = *m_slider;
		const auto original = m_sliderOriginal;
		const auto value = InlineSliderValue(event->pos());
		dynamic_cast<ShaderComputationModel*>(m_model.get())->PreviewInlineSlider(
			slider.node, slider.index, original);
		if (auto* item = m_scene->nodeGraphicsObject(slider.node)) item->update();
		EndGesture();
		if (value.toStdString() != original) emit inlineDefaultRequested(slider.node, slider.index, value);
	}
	else if (event->button() == Qt::MiddleButton && m_panning)
	{
		EndGesture();
	}
	else if (event->button() == Qt::LeftButton && m_wire)
	{
		const auto link = viewport()->rect().contains(event->pos()) ? DropConnection(event->pos()) : std::nullopt;
		EndGesture();
		if (link)
			emit connectionRequested(*link);
	}
	else if (event->button() == Qt::LeftButton && m_moving)
	{
		const auto id = m_moving->nodeId();
		const auto position = mapToScene(event->pos()) - m_nodeGrip;
		if ((event->pos() - m_pressPosition).manhattanLength() >= QApplication::startDragDistance())
		{
			// Keep the drop visible until the Editor publishes its coordinates.
			m_moving->setPos(position);
			EndGesture();
			emit nodeMoveRequested(id, position);
		}
		else
		{
			CancelGesture();
		}
	}
	else
	{
		QGraphicsView::mouseReleaseEvent(event);
		return;
	}
	event->accept();
}

void NodeEditor::CapturePointer()
{
	setFocus(Qt::MouseFocusReason);
	if (viewport()->isVisible())
		viewport()->grabMouse();
}

void NodeEditor::CancelGesture()
{
	if (m_moving)
		m_moving->setPos(m_moveOrigin);
	if (m_resizing)
	{
		PreviewWidth(m_resizing, m_resizeOriginWidth);
		m_resizing->setPos(m_resizeOriginPosition);
	}
	if (m_slider)
	{
		dynamic_cast<ShaderComputationModel*>(m_model.get())->PreviewInlineSlider(
			m_slider->node, m_slider->index, m_sliderOriginal);
		if (auto* item = m_scene->nodeGraphicsObject(m_slider->node)) item->update();
	}
	EndGesture();
}

void NodeEditor::EndGesture()
{
	m_moving.clear();
	m_resizing.clear();
	m_resizeFromLeft = false;
	m_wire.reset();
	m_slider.reset();
	m_sliderOriginal.clear();
	m_sliderPreview.clear();
	m_panning = false;
	viewport()->setCursor(Qt::ArrowCursor);
	if (QWidget::mouseGrabber() == viewport())
		viewport()->releaseMouse();
	viewport()->update();
}

void NodeEditor::keyPressEvent(QKeyEvent* event)
{
	if (event->key() == Qt::Key_Escape && HasActiveGesture())
	{
		CancelGesture();
		event->accept();
		return;
	}
	QGraphicsView::keyPressEvent(event);
}

void NodeEditor::hideEvent(QHideEvent* event)
{
	CancelGesture();
	QGraphicsView::hideEvent(event);
}

bool NodeEditor::viewportEvent(QEvent* event)
{
	// Crossing the canvas boundary retains capture. A real grab loss (such as
	// another window taking the pointer) ends a gesture that can no longer finish.
	if (event->type() == QEvent::UngrabMouse && HasActiveGesture())
		CancelGesture();
	return GraphicsView::viewportEvent(event);
}

void NodeEditor::drawBackground(QPainter* painter, const QRectF& rect)
{
	painter->fillRect(rect, m_canvasBackground);
	// Keep the dot grid quiet and evenly spaced on screen when zooming out.
	qreal spacing = 24;
	while (spacing * transform().m11() < 12)
		spacing *= 2;
	// Rasterize one repeating dot instead of thousands of antialiased points on zoom.
	const qreal period = spacing * std::abs(painter->deviceTransform().m11());
	const int pixels = static_cast<int>(std::ceil(period));
	// Compensate for tile rounding so the diameter remains two logical screen pixels.
	const qreal radius = painter->device()->devicePixelRatioF() * pixels / period;
	QImage tile(pixels, pixels, QImage::Format_ARGB32_Premultiplied);
	tile.fill(Qt::transparent);
	{
		QPainter dot(&tile);
		dot.setRenderHint(QPainter::Antialiasing);
		dot.setPen(Qt::NoPen);
		dot.setBrush(m_gridColor);
		// Split the dot across tile corners to keep it anchored to scene-grid intersections.
		for (qreal x : {0.0, qreal(pixels)})
			for (qreal y : {0.0, qreal(pixels)})
				dot.drawEllipse(QPointF(x, y), radius, radius);
	}
	QBrush grid(tile);
	grid.setTransform(QTransform::fromScale(spacing / pixels, spacing / pixels));
	painter->save();
	painter->setRenderHint(QPainter::SmoothPixmapTransform);
	painter->fillRect(rect, grid);
	painter->restore();
}

void NodeEditor::drawForeground(QPainter* painter, const QRectF& rect)
{
	QGraphicsView::drawForeground(painter, rect);
	if (!m_wire)
		return;
	const QPointF start = SocketPosition(*m_wire);
	const qreal bend = std::max(40.0, std::abs(m_wireEnd.x() - start.x()) / 2);
	const QPointF tangent(m_wire->side == PortType::Out ? bend : -bend, 0);
	QPainterPath curve(start);
	curve.cubicTo(start + tangent, m_wireEnd - tangent, m_wireEnd);
	const auto type = m_model->portData(m_wire->node, m_wire->side, m_wire->index,
	                                  PortRole::DataType).value<NodeDataType>();
	const auto color = node_editor_style::DataTypeColor(*this, type.id);
	painter->save();
	painter->setBrush(Qt::NoBrush);
	painter->setPen(QPen(m_accentColor, m_wireWidth + 4, Qt::SolidLine, Qt::RoundCap));
	painter->drawPath(curve);
	painter->setPen(QPen(color, m_wireWidth, Qt::DashLine, Qt::RoundCap));
	painter->drawPath(curve);
	painter->setPen(QPen(m_inkColor, m_wireWidth));
	painter->setBrush(color);
	painter->drawEllipse(m_wireEnd, 5, 5);
	painter->restore();
}

void NodeEditor::contextMenuEvent(QContextMenuEvent* event)
{
	const auto socket = SocketAt(event->pos());
	const auto* node = NodeAt(event->pos());
	if (!node)
		return;
	const auto id = node->nodeId();
	event->accept();
	auto* menu = new QMenu(this);
	menu->setAttribute(Qt::WA_DeleteOnClose);
	QString info = socket ? SocketCaption(*socket) : m_model->nodeData(id, NodeRole::Caption).toString();
	if (socket)
	{
		const auto type = m_model->portData(id, socket->side, socket->index, PortRole::DataType).value<NodeDataType>();
		if (!type.name.isEmpty())
			info += "  (" + type.name + ")";
	}
	menu->addSection(info);
	if (m_labelEditing && !m_model->nodeFlags(id).testFlag(NodeFlag::Locked))
	{
		const auto side = socket ? socket->side : PortType::None;
		const auto index = socket ? socket->index : InvalidPortIndex;
		auto* rename = menu->addAction(I18n::instance().translate("Rename…"));
		rename->setObjectName("renameGraphLabel");
		connect(rename, &QAction::triggered, menu, [this, id, side, index] {
			emit renameRequested(id, side, index, false);
		});
		auto* reset = menu->addAction(I18n::instance().translate("Reset Name"));
		reset->setObjectName("resetGraphLabel");
		connect(reset, &QAction::triggered, menu, [this, id, side, index] {
			emit renameRequested(id, side, index, true);
		});
	}
	const auto links = socket ? m_model->connections(socket->node, socket->side, socket->index)
	                          : std::unordered_set<ConnectionId>{};
	if (!links.empty())
		menu->addSeparator();
	const QString disconnect = I18n::instance().translate("Disconnect");
	QMenu* choices = links.size() > 1 ? menu->addMenu(disconnect) : menu;
	std::vector<ConnectionId> destinations(links.begin(), links.end());
	std::ranges::sort(destinations, {}, [](auto link) { return std::pair(link.inNodeId, link.inPortIndex); });
	for (auto link : destinations)
	{
		const QString label = choices == menu ? disconnect
			: m_model->nodeData(link.inNodeId, NodeRole::Caption).toString() + "."
			  + SocketCaption({link.inNodeId, PortType::In, link.inPortIndex});
		auto* action = choices->addAction(label);
		action->setObjectName("disconnectGraphSocket");
		action->setEnabled(m_model->detachPossible(link));
		connect(action, &QAction::triggered, menu, [this, link] {
			emit disconnectRequested(link);
		});
	}
	connect(m_model.get(), &AbstractGraphModel::modelReset, menu, &QMenu::close);
	menu->popup(event->globalPos());
}

} // namespace neurus
