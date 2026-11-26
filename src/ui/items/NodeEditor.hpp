#pragma once

#include <QtNodes/GraphicsView>

#include <memory>

namespace QtNodes { class AbstractGraphModel; class BasicGraphicsScene; }

namespace neurus {

/** QtNodes canvas for inspecting a model with pan, zoom and named socket hit testing. */
class NodeEditor final : public QtNodes::GraphicsView
{
	Q_OBJECT

public:
	explicit NodeEditor(std::unique_ptr<QtNodes::AbstractGraphModel> model, QWidget* parent = nullptr);
	~NodeEditor() override;
	QtNodes::BasicGraphicsScene& Scene() { return *m_scene; }
	void FitDocument();

protected:
	void showEvent(QShowEvent* event) override;
	void mousePressEvent(QMouseEvent* event) override;
	void mouseMoveEvent(QMouseEvent* event) override { QGraphicsView::mouseMoveEvent(event); }
	void keyPressEvent(QKeyEvent* event) override { QGraphicsView::keyPressEvent(event); }
	void keyReleaseEvent(QKeyEvent* event) override { QGraphicsView::keyReleaseEvent(event); }
	void contextMenuEvent(QContextMenuEvent* event) override;

private:
	std::unique_ptr<QtNodes::AbstractGraphModel> m_model;
	std::unique_ptr<QtNodes::BasicGraphicsScene> m_scene;
	bool m_fitOnShow = false;
};

} // namespace neurus
