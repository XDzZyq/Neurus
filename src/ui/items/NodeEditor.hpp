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

public:
	explicit NodeEditor(std::unique_ptr<QtNodes::AbstractGraphModel> model, QWidget* parent = nullptr);
	~NodeEditor() override;
	QtNodes::BasicGraphicsScene& Scene() { return *m_scene; }
	void FitDocument();

signals:
	void nodeMoveRequested(QtNodes::NodeId id, QPointF position);
	void connectionRequested(QtNodes::ConnectionId link);
	void disconnectRequested(QtNodes::ConnectionId link);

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
};

} // namespace neurus
