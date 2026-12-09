#pragma once

#include <QtNodes/GraphicsView>
#include <QPointer>

#include <memory>
#include <optional>
#include <utility>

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
	Q_PROPERTY(QColor accentText MEMBER m_accentText)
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
	bool HasActiveGesture() const { return m_wire.has_value() || m_slider.has_value() || m_moving || m_resizing || m_panning; }
	void CancelActiveGesture() { CancelGesture(); }
	void SetLabelEditingEnabled(bool enabled) { m_labelEditing = enabled; }

signals:
	void nodeMoveRequested(QtNodes::NodeId id, QPointF position);
	void nodeResizeRequested(QtNodes::NodeId id, int width, QPointF position, bool fromLeft);
	void nodeSelected(QtNodes::NodeId id);
	void nodeDoubleClicked(QtNodes::NodeId id);
	void connectionRequested(QtNodes::ConnectionId link);
	void disconnectRequested(QtNodes::ConnectionId link);
	void renameRequested(QtNodes::NodeId id, QtNodes::PortType side, QtNodes::PortIndex index, bool reset);
	void inlineDefaultRequested(QtNodes::NodeId id, QtNodes::PortIndex index, QString value);

protected:
	void showEvent(QShowEvent* event) override;
	void hideEvent(QHideEvent* event) override;
	bool viewportEvent(QEvent* event) override;
	void wheelEvent(QWheelEvent* event) override;
	void mousePressEvent(QMouseEvent* event) override;
	void mouseDoubleClickEvent(QMouseEvent* event) override;
	void mouseMoveEvent(QMouseEvent* event) override;
	void mouseReleaseEvent(QMouseEvent* event) override;
	void keyPressEvent(QKeyEvent* event) override;
	void keyReleaseEvent(QKeyEvent* event) override { QGraphicsView::keyReleaseEvent(event); }
	void contextMenuEvent(QContextMenuEvent* event) override;
	void drawBackground(QPainter* painter, const QRectF& rect) override;
	void changeEvent(QEvent* event) override;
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
	std::optional<Socket> InlineSliderAt(QPoint pos) const;
	std::optional<std::pair<QtNodes::NodeGraphicsObject*, bool>> WidthEdgeAt(QPoint pos) const;
	int PreviewWidth(QtNodes::NodeGraphicsObject* node, int width);
	QString InlineSliderValue(QPoint pos) const;
	QString SocketCaption(Socket socket) const;
	QPointF SocketPosition(Socket socket) const;
	std::optional<QtNodes::ConnectionId> DropConnection(QPoint pos) const;
	void ApplyPalette();
	void CapturePointer();
	void CancelGesture();
	void EndGesture();

	std::unique_ptr<QtNodes::AbstractGraphModel> m_model;
	std::unique_ptr<QtNodes::BasicGraphicsScene> m_scene;
	bool m_fitOnShow = false;
	bool m_labelEditing = true;
	bool m_panning = false;
	QPoint m_lastPanPosition;
	QPointer<QtNodes::NodeGraphicsObject> m_moving;
	QPointer<QtNodes::NodeGraphicsObject> m_resizing;
	int m_resizeOriginWidth = 0;
	qreal m_resizePressSceneX = 0.0;
	QPointF m_resizeOriginPosition;
	bool m_resizeFromLeft = false;
	QPoint m_pressPosition;
	QPointF m_moveOrigin;
	QPointF m_nodeGrip;
	std::optional<Socket> m_wire;
	std::optional<Socket> m_slider;
	std::string m_sliderOriginal;
	QString m_sliderPreview;
	QPointF m_wireEnd;
	// QSS supplies the canvas theme through qproperty-* declarations.
	QColor m_canvasBackground;
	QColor m_nodeBackground;
	QColor m_nodeHeader;
	QColor m_inkColor;
	QColor m_accentColor;
	QColor m_accentText;
	QColor m_gridColor;
	QColor m_mutedText;
	QColor m_shadowColor;
	QColor m_imageColor;
	QColor m_arrayColor;
	QColor m_cubeColor;
	QColor m_vector2Color;
	QColor m_vector3Color;
	QColor m_vector4Color;
	QColor m_scalarColor;
	QColor m_integerColor;
	QColor m_depthColor;
	QColor m_logicalColor;
	qreal m_nodeRadius = 6;
	qreal m_wireWidth = 1.6;
};

} // namespace neurus
