#pragma once

#include <QtNodes/GraphicsView>
#include <QPointer>

#include <memory>
#include <optional>

namespace QtNodes { class AbstractGraphModel; class BasicGraphicsScene; class NodeGraphicsObject; }

namespace neurus {

/** QtNodes canvas that previews gestures and submits completed edits to its host. */
class NodeEditor final : public QtNodes::GraphicsView
{
	Q_OBJECT
	Q_PROPERTY(QColor canvasBackground MEMBER m_canvasBackground)
	Q_PROPERTY(QColor nodeBackground MEMBER m_nodeBackground)
	Q_PROPERTY(QColor nodeHeader MEMBER m_nodeHeader)
	Q_PROPERTY(QColor inkColor MEMBER m_inkColor)
	Q_PROPERTY(QColor accentColor MEMBER m_accentColor)
	Q_PROPERTY(QColor gridColor MEMBER m_gridColor)
	Q_PROPERTY(QColor mutedText MEMBER m_mutedText)
	Q_PROPERTY(QColor shadowColor MEMBER m_shadowColor)
	Q_PROPERTY(QColor imageColor MEMBER m_imageColor)
	Q_PROPERTY(QColor arrayColor MEMBER m_arrayColor)
	Q_PROPERTY(QColor cubeColor MEMBER m_cubeColor)
	Q_PROPERTY(QColor vector2Color MEMBER m_vector2Color)
	Q_PROPERTY(QColor vector3Color MEMBER m_vector3Color)
	Q_PROPERTY(QColor vector4Color MEMBER m_vector4Color)
	Q_PROPERTY(QColor scalarColor MEMBER m_scalarColor)
	Q_PROPERTY(QColor integerColor MEMBER m_integerColor)
	Q_PROPERTY(QColor depthColor MEMBER m_depthColor)
	Q_PROPERTY(QColor logicalColor MEMBER m_logicalColor)
	Q_PROPERTY(qreal nodeRadius MEMBER m_nodeRadius)
	Q_PROPERTY(qreal wireWidth MEMBER m_wireWidth)

public:
	explicit NodeEditor(std::unique_ptr<QtNodes::AbstractGraphModel> model, QWidget* parent = nullptr);
	~NodeEditor() override;
	QtNodes::BasicGraphicsScene& Scene() { return *m_scene; }
	void FitDocument();
	bool HasActiveGesture() const { return m_wire.has_value() || m_moving || m_panning; }

signals:
	void nodeMoveRequested(QtNodes::NodeId id, QPointF position);
	void nodeSelected(QtNodes::NodeId id);
	void connectionRequested(QtNodes::ConnectionId link);
	void disconnectRequested(QtNodes::ConnectionId link);
	void renameRequested(QtNodes::NodeId id, QtNodes::PortType side, QtNodes::PortIndex index, bool reset);

protected:
	void showEvent(QShowEvent* event) override;
	void hideEvent(QHideEvent* event) override;
	bool viewportEvent(QEvent* event) override;
	void wheelEvent(QWheelEvent* event) override;
	void mousePressEvent(QMouseEvent* event) override;
	void mouseMoveEvent(QMouseEvent* event) override;
	void mouseReleaseEvent(QMouseEvent* event) override;
	void keyPressEvent(QKeyEvent* event) override;
	void keyReleaseEvent(QKeyEvent* event) override { QGraphicsView::keyReleaseEvent(event); }
	void contextMenuEvent(QContextMenuEvent* event) override;
	void drawBackground(QPainter* painter, const QRectF& rect) override;
	void drawForeground(QPainter* painter, const QRectF& rect) override;

private:
	struct Socket
	{
		QtNodes::NodeId node;
		QtNodes::PortType side;
		QtNodes::PortIndex index;
	};
	QtNodes::NodeGraphicsObject* NodeAt(QPoint pos) const;
	std::optional<Socket> SocketAt(QPoint pos) const;
	QString SocketCaption(Socket socket) const;
	QPointF SocketPosition(Socket socket) const;
	std::optional<QtNodes::ConnectionId> DropConnection(QPoint pos) const;
	void CapturePointer();
	void CancelGesture();
	void EndGesture();

	std::unique_ptr<QtNodes::AbstractGraphModel> m_model;
	std::unique_ptr<QtNodes::BasicGraphicsScene> m_scene;
	bool m_fitOnShow = false;
	bool m_panning = false;
	QPoint m_lastPanPosition;
	QPointer<QtNodes::NodeGraphicsObject> m_moving;
	QPoint m_pressPosition;
	QPointF m_moveOrigin;
	QPointF m_nodeGrip;
	std::optional<Socket> m_wire;
	QPointF m_wireEnd;
	// QSS supplies the canvas theme through qproperty-* declarations.
	QColor m_canvasBackground = Qt::white;
	QColor m_nodeBackground = Qt::white;
	QColor m_nodeHeader = Qt::lightGray;
	QColor m_inkColor = Qt::black;
	QColor m_accentColor = Qt::yellow;
	QColor m_gridColor = Qt::lightGray;
	QColor m_mutedText = Qt::darkGray;
	QColor m_shadowColor = Qt::transparent;
	QColor m_imageColor = Qt::darkCyan;
	QColor m_arrayColor = Qt::blue;
	QColor m_cubeColor = Qt::darkMagenta;
	QColor m_vector2Color = QColor(168, 132, 36);
	QColor m_vector3Color = QColor(193, 108, 54);
	QColor m_vector4Color = QColor(185, 77, 67);
	QColor m_scalarColor = Qt::darkGreen;
	QColor m_integerColor = Qt::darkRed;
	QColor m_depthColor = Qt::darkBlue;
	QColor m_logicalColor = Qt::darkGray;
	qreal m_nodeRadius = 6;
	qreal m_wireWidth = 1.6;
};

} // namespace neurus
