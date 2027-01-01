#include "ui/panels/ShaderGraphEditor.hpp"

#include "asset/data/RenderGraphData.hpp"
#include "asset/data/shader/ShaderUnit.hpp"
#include "editor/Editor.hpp"
#include "editor/events/GraphEvents.hpp"
#include "editor/events/SceneEvents.hpp"
#include "asset/ResourceManager.hpp"
#include "scene/Mesh.hpp"
#include "scene/Scene.hpp"
#include "ui/items/NodeEditor.hpp"
#include "ui/items/NodeEditorStyle.hpp"
#include "ui/items/ShaderComputationEditor.hpp"
#include "ui/models/ShaderComputationModel.hpp"
#include "asset/data/shader/ShaderGraphLayout.hpp"

#include <QtNodes/BasicGraphicsScene>
#include <QtNodes/internal/ConnectionGraphicsObject.hpp>
#include <QtNodes/internal/NodeGraphicsObject.hpp>

#include <QApplication>
#include <QComboBox>
#include <QContextMenuEvent>
#include <QGraphicsItem>
#include <QGraphicsScene>
#include <QGraphicsView>
#include <QLineF>
#include <QMap>
#include <QMenu>
#include <QInputDialog>
#include <QImage>
#include <QMouseEvent>
#include <QPainter>
#include <QPushButton>
#include <QWheelEvent>
#include <QtTest/QTest>
#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>

namespace {

class BackgroundPainter : public QGraphicsView
{
public:
	static void Paint(QGraphicsView& view, QPainter* painter, const QRectF& rect)
	{
		// Dispatch the protected virtual directly: QGraphicsView::render replaces the caller's clip.
		const auto paint = &BackgroundPainter::drawBackground;
		(view.*paint)(painter, rect);
	}
};

QGraphicsItem* FindGraphNode(QGraphicsScene* scene, const QString& name)
{
	for (auto* item : scene->items())
	{
		const auto id = item->data(0);
		if (id.isValid() && id.toString() == name)
			return item;
	}
	return nullptr;
}

} // namespace

namespace {

class GraphGestureTest : public ::testing::Test
{
protected:
	void SetUp() override
	{
		editor.Initialize();
		editor.NewScene();
		editor.GetEventQueue().Emit(neurus::editor::intent::CreateRenderGraph{});
		QObject::connect(&panel, &neurus::ShaderGraphEditor::nodeMoveRequested,
		                 [&](const auto& request) { editor.OnUIEvent(request); });
		QObject::connect(&panel, &neurus::ShaderGraphEditor::nodeResizeRequested,
		                 [&](const auto& request) { editor.OnUIEvent(request); });
		QObject::connect(&panel, &neurus::ShaderGraphEditor::nodeAddRequested,
		                 [&](const auto& request) { editor.OnUIEvent(request); });
		QObject::connect(&panel, &neurus::ShaderGraphEditor::connectionRequested,
		                 [&](const auto& request) { editor.OnUIEvent(request); });
		QObject::connect(&panel, &neurus::ShaderGraphEditor::selectionRequested,
		                 [&](const auto& request) { editor.OnUIEvent(request); });
		QObject::connect(&panel, &neurus::ShaderGraphEditor::aliasRequested,
		                 [&](const auto& request) { editor.OnUIEvent(request); });
		panel.resize(1040, 560);
		panel.show();
		view = panel.findChild<neurus::NodeEditor*>("renderGraphCanvas");
		ASSERT_NE(view, nullptr);
		Refresh();
		QCoreApplication::processEvents();
	}

	void Select(const std::string& node)
	{
		editor.GetEventQueue().Emit(neurus::editor::event::GraphNodeSelectionRequested{editor.GetRenderGraph().GetObjectID(), node});
		Refresh();
	}

	void Refresh()
	{
		neurus::UIContext context;
		context.renderGraph = editor.GetRenderGraphView();
		panel.Refresh(context);
	}

	void OpenAddMenu()
	{
		// Route Shift+A through Qt's active widget hierarchy without requiring
		// the native test runner to own the OS foreground window.
		QT_IGNORE_DEPRECATIONS(QApplication::setActiveWindow(&panel);)
		view->setFocus();
		ASSERT_EQ(QApplication::focusWidget(), view);
		QTest::keyClick(view, Qt::Key_A, Qt::ShiftModifier);
		QTRY_VERIFY(QApplication::activePopupWidget() != nullptr);
	}

	QtNodes::NodeGraphicsObject* Node(const QString& name)
	{
		return qgraphicsitem_cast<QtNodes::NodeGraphicsObject*>(FindGraphNode(view->scene(), name));
	}

	QPoint Socket(const QString& name, QtNodes::PortType side, bool label = false)
	{
		auto* node = Node(name);
		if (!node)
			return {-1, -1};
		const auto& geometry = view->Scene().nodeGeometry();
		const auto local = label ? geometry.portTextPosition(node->nodeId(), side, 0) + QPointF(5, -2)
		                         : geometry.portPosition(node->nodeId(), side, 0);
		return view->mapFromScene(node->mapToScene(local));
	}

	void Drag(QPoint from, QPoint to)
	{
		auto* viewport = view->viewport();
		ASSERT_TRUE(viewport->rect().contains(from));
		ASSERT_TRUE(viewport->rect().contains(to));
		QTest::mousePress(viewport, Qt::LeftButton, {}, from);
		QTest::mouseMove(viewport, (from + to) / 2);
		QTest::mouseMove(viewport, to);
		QTest::mouseRelease(viewport, Qt::LeftButton, {}, to);
		editor.Edit();
		Refresh();
	}

	void ChooseContextAction(QPoint position, const QString& name)
	{
		auto* viewport = view->viewport();
		QContextMenuEvent context(QContextMenuEvent::Mouse, position, viewport->mapToGlobal(position));
		QApplication::sendEvent(viewport, &context);
		auto* menu = qobject_cast<QMenu*>(QApplication::activePopupWidget());
		ASSERT_NE(menu, nullptr);
		const auto actions = menu->actions();
		const auto action = std::ranges::find_if(actions, [&](auto* item) { return item->objectName() == name; });
		ASSERT_NE(action, actions.end());
		QTest::mouseClick(menu, Qt::LeftButton, {}, menu->actionGeometry(*action).center());
		QCoreApplication::processEvents();
	}

	void ExpectWiresAtSockets(QtNodes::NodeId id)
	{
		auto& scene = view->Scene();
		const auto edges = scene.graphModel().allConnectionIds(id);
		ASSERT_FALSE(edges.empty());
		for (const auto edge : edges)
		{
			auto* wire = scene.connectionGraphicsObject(edge);
			ASSERT_NE(wire, nullptr);
			for (const auto side : {QtNodes::PortType::In, QtNodes::PortType::Out})
			{
				const bool input = side == QtNodes::PortType::In;
				const auto nodeId = input ? edge.inNodeId : edge.outNodeId;
				const auto port = input ? edge.inPortIndex : edge.outPortIndex;
				const auto* node = scene.nodeGraphicsObject(nodeId);
				ASSERT_NE(node, nullptr);
				const auto socket = scene.nodeGeometry().portScenePosition(nodeId, side, port, node->sceneTransform());
				const auto end = wire->mapToScene(wire->endPoint(side));
				EXPECT_LT(QLineF(socket, end).length(), 0.01);
			}
		}
	}

	neurus::Editor editor{nullptr};
	neurus::ShaderGraphEditor panel;
	neurus::NodeEditor* view = nullptr;
};

TEST_F(GraphGestureTest, NodeClickSwitchesSelectionWithoutRebuildingTheCanvasAndUndoRestoresObject)
{
	auto mesh = editor.GetResourceManager().Load<neurus::Mesh>();
	editor.GetScene().UseMesh(mesh);
	editor.GetEventQueue().Emit(neurus::editor::intent::SelectObject{mesh->GetObjectID(), 0});
	Refresh();
	auto* card = Node("compose");
	ASSERT_NE(card, nullptr);
	const QPointer<QtNodes::NodeGraphicsObject> original(card);
	const auto transform = view->transform();
	const auto revision = editor.GetRenderGraphView().revision;
	const auto history = editor.GetHistory().undo.size();
	const auto pos = view->mapFromScene(card->mapToScene(QPointF(25, 12)));
	ASSERT_TRUE(view->viewport()->rect().contains(pos));
	QTest::mouseClick(view->viewport(), Qt::LeftButton, {}, pos);
	editor.Edit();
	Refresh();
	EXPECT_EQ(Node("compose"), original.data());
	EXPECT_TRUE(Node("compose")->isSelected());
	EXPECT_EQ(view->transform(), transform);
	EXPECT_EQ(editor.GetRenderGraphView().revision, revision);
	EXPECT_EQ(editor.GetRenderGraph().selections.GetActiveObject(), "compose");
	EXPECT_EQ(editor.GetScene().selections.GetSelectionCount(), 0u);
	EXPECT_EQ(editor.GetHistory().undo.size(), history + 1);
	editor.GetOperations().Undo();
	Refresh();
	EXPECT_EQ(editor.GetScene().selections.GetActiveObject(), mesh.get());
	EXPECT_EQ(editor.GetRenderGraph().selections.GetSelectionCount(), 0u);
	EXPECT_EQ(Node("compose"), original.data());
	EXPECT_FALSE(Node("compose")->isSelected());
	EXPECT_EQ(view->transform(), transform);
	editor.GetOperations().Redo();
	Refresh();
	EXPECT_TRUE(Node("compose")->isSelected());
	EXPECT_EQ(editor.GetScene().selections.GetSelectionCount(), 0u);
}

TEST_F(GraphGestureTest, AddPopupCancelsWithoutEditingAndAddsOneCustomNode)
{
	const auto history = editor.GetHistory().undo.size();
	OpenAddMenu();
	auto* menu = qobject_cast<QMenu*>(QApplication::activePopupWidget());
	ASSERT_NE(menu, nullptr);
	EXPECT_EQ(menu->objectName(), "renderGraphAddMenu");
	ASSERT_EQ(menu->actions().size(), 4);
	EXPECT_TRUE(menu->actions()[0]->isEnabled());
	EXPECT_TRUE(menu->actions()[1]->isEnabled());
	EXPECT_FALSE(menu->actions()[2]->isEnabled());
	EXPECT_FALSE(menu->actions()[3]->isEnabled());
	EXPECT_EQ(editor.GetRenderGraph().nodes.size(), 11u);
	EXPECT_EQ(editor.GetHistory().undo.size(), history);
	QTest::keyClick(menu, Qt::Key_Escape);
	QTRY_VERIFY(QApplication::activePopupWidget() == nullptr);
	editor.Edit();
	EXPECT_EQ(editor.GetHistory().undo.size(), history);
	EXPECT_EQ(editor.GetRenderGraph().nodes.size(), 11u);

	OpenAddMenu();
	menu = qobject_cast<QMenu*>(QApplication::activePopupWidget());
	ASSERT_NE(menu, nullptr);
	QTest::mouseClick(menu, Qt::LeftButton, {}, menu->actionGeometry(menu->actions().front()).center());
	QCoreApplication::processEvents();
	editor.Edit();
	Refresh();
	EXPECT_EQ(editor.GetRenderGraph().nodes.size(), 12u);
	EXPECT_EQ(editor.GetHistory().undo.size(), history + 1);
	ASSERT_NE(Node("empty_pass"), nullptr);
	EXPECT_TRUE(Node("empty_pass")->isSelected());
	EXPECT_EQ(editor.GetRenderGraph().sceneOutputs.at("color").node, "fxaa");
}

TEST_F(GraphGestureTest, CameraPopupCreatesTypedSourceAndConnectsOnlyToCameraInputs)
{
	OpenAddMenu();
	auto* menu = qobject_cast<QMenu*>(QApplication::activePopupWidget());
	ASSERT_NE(menu, nullptr);
	ASSERT_EQ(menu->actions().size(), 4);
	auto* action = menu->actions().at(1);
	EXPECT_FALSE(action->icon().isNull());
	QTest::mouseClick(menu, Qt::LeftButton, {}, menu->actionGeometry(action).center());
	QCoreApplication::processEvents();
	editor.Edit();
	Refresh();
	auto* source = Node("camera_2");
	auto* geometry = Node("geometry");
	auto* compose = Node("compose");
	auto* fxaa = Node("fxaa");
	ASSERT_NE(source, nullptr);
	ASSERT_NE(geometry, nullptr);
	ASSERT_NE(compose, nullptr);
	ASSERT_NE(fxaa, nullptr);
	EXPECT_FALSE(editor.GetActiveShaderView().canCreate);
	auto& model = view->Scene().graphModel();
	EXPECT_FALSE(model.nodeData(source->nodeId(), neurus::node_editor_style::HEADER_ICON_ROLE).value<QIcon>().isNull());
	EXPECT_EQ(model.nodeData(source->nodeId(), QtNodes::NodeRole::InPortCount).toUInt(), 0u);
	EXPECT_EQ(model.nodeData(source->nodeId(), QtNodes::NodeRole::OutPortCount).toUInt(), 1u);
	const QtNodes::ConnectionId cameraLink{source->nodeId(), 0, geometry->nodeId(), 0};
	EXPECT_TRUE(model.connectionPossible(cameraLink));
	EXPECT_FALSE(model.connectionPossible({source->nodeId(), 0, compose->nodeId(), 0}));
	EXPECT_FALSE(model.connectionPossible({fxaa->nodeId(), 0, geometry->nodeId(), 0}));
	view->connectionRequested(cameraLink);
	editor.Edit();
	Refresh();
	const auto* input = editor.GetRenderGraph().FindNode("geometry")->inputs.front().get();
	ASSERT_NE(input->incoming.from, nullptr);
	EXPECT_EQ(input->incoming.from->owner->name, "camera_2");
	editor.GetOperations().Undo();
	EXPECT_EQ(input->incoming.from->owner->name, "camera");
}

TEST_F(GraphGestureTest, WheelAndBackgroundDragNavigateWithoutEditing)
{
	const auto history = editor.GetHistory().undo.size();
	const auto revision = editor.GetRenderGraphView().revision;
	auto* viewport = view->viewport();
	const QPoint empty(10, 10);
	ASSERT_EQ(view->itemAt(empty), nullptr);
	const auto oldOrigin = view->mapToScene(empty);
	EXPECT_EQ(viewport->cursor().shape(), Qt::ArrowCursor);
	Drag(empty, empty + QPoint(55, 35));
	EXPECT_EQ(view->mapToScene(empty), oldOrigin);
	EXPECT_EQ(viewport->cursor().shape(), Qt::ArrowCursor);
	QTest::mousePress(viewport, Qt::MiddleButton, {}, empty);
	EXPECT_EQ(viewport->cursor().shape(), Qt::ClosedHandCursor);
	QTest::mouseMove(viewport, empty + QPoint(55, 35));
	EXPECT_EQ(viewport->cursor().shape(), Qt::ClosedHandCursor);
	QTest::mouseRelease(viewport, Qt::MiddleButton, {}, empty + QPoint(55, 35));
	EXPECT_EQ(viewport->cursor().shape(), Qt::ArrowCursor);
	EXPECT_NE(view->mapToScene(empty), oldOrigin);
	const QPoint cursor(viewport->width() / 4, viewport->height() / 3);
	const QPointF anchor = view->mapToScene(cursor);
	for (const int delta : {120, -120})
	{
		const auto scale = view->transform().m11();
		QWheelEvent wheel(cursor, viewport->mapToGlobal(cursor), {}, QPoint(0, delta),
		                  Qt::NoButton, Qt::NoModifier, Qt::NoScrollPhase, false);
		QApplication::sendEvent(viewport, &wheel);
		if (delta > 0)
			EXPECT_GT(view->transform().m11(), scale);
		else
			EXPECT_LT(view->transform().m11(), scale);
		EXPECT_LE(QLineF(view->mapFromScene(anchor), cursor).length(), 2.);
	}
	EXPECT_EQ(editor.GetHistory().undo.size(), history);
	EXPECT_EQ(editor.GetRenderGraphView().revision, revision);

	editor.GetEventQueue().Emit(neurus::editor::intent::RenameRenderGraphNode{"compose", "final_compose"});
	Refresh();
	EXPECT_NE(Node("final_compose"), nullptr);
	EXPECT_LE(QLineF(view->mapFromScene(anchor), cursor).length(), 2.);
}

TEST_F(GraphGestureTest, ClippedGridMatchesFullRenderAtFractionalZoom)
{
	for (auto* item : view->scene()->items())
		item->hide();
	for (const qreal scale : {0.25, 0.49, 0.5, 0.51, 0.73, 1.0, 2.0, 4.0})
	{
		SCOPED_TRACE(scale);
		view->setTransform(QTransform::fromScale(scale, scale));
		view->centerOn(-137, -91);
		QCoreApplication::processEvents();
		const QRect area = view->viewport()->rect();
		const QRectF sceneArea = view->mapToScene(area).boundingRect();
		const QRegion clips[] = {
			QRegion(0, 0, 7, area.height()) | QRegion(0, 0, area.width(), 5),
			QRegion(area.width() - 9, 0, 9, area.height()) | QRegion(0, area.height() - 3, area.width(), 3),
		};
		for (const qreal dpr : {1.0, 1.5, 2.0})
		{
			SCOPED_TRACE(dpr);
			QImage full(area.size() * dpr, QImage::Format_ARGB32_Premultiplied);
			full.setDevicePixelRatio(dpr);
			full.fill(Qt::transparent);
			{
				QPainter painter(&full);
				painter.setRenderHint(QPainter::Antialiasing);
				painter.setWorldTransform(view->viewportTransform());
				BackgroundPainter::Paint(*view, &painter, sceneArea);
			}
			QImage plain(full.size(), full.format());
			plain.setDevicePixelRatio(dpr);
			plain.fill(view->property("canvasBackground").value<QColor>());
			ASSERT_NE(full, plain); // The comparison must include visible grid dots.
			for (const QRegion& clip : clips)
			{
				QImage expected(full.size(), full.format());
				expected.setDevicePixelRatio(dpr);
				expected.fill(Qt::transparent);
				QImage clipped = expected.copy();
				{
					QPainter painter(&expected);
					painter.setClipRegion(clip);
					painter.drawImage(QPointF{}, full);
				}
				{
					QPainter painter(&clipped);
					painter.setRenderHint(QPainter::Antialiasing);
					painter.setClipRegion(clip);
					painter.setWorldTransform(view->viewportTransform());
					BackgroundPainter::Paint(*view, &painter, sceneArea);
				}
				int largestDifference = 0;
				bool sameAlpha = true;
				for (int y = 0; y < clipped.height(); ++y)
				{
					const auto* actualRow = reinterpret_cast<const QRgb*>(clipped.constScanLine(y));
					const auto* expectedRow = reinterpret_cast<const QRgb*>(expected.constScanLine(y));
					for (int x = 0; x < clipped.width(); ++x)
					{
						const QRgb actual = actualRow[x], reference = expectedRow[x];
						if (actual == reference)
							continue;
						largestDifference = std::max({largestDifference, std::abs(qRed(actual) - qRed(reference)),
							std::abs(qGreen(actual) - qGreen(reference)), std::abs(qBlue(actual) - qBlue(reference))});
						sameAlpha &= qAlpha(actual) == qAlpha(reference);
					}
				}
				// Fractional texture sampling and blending can round by two levels on clipped spans.
				EXPECT_LE(largestDifference, 2);
				EXPECT_TRUE(sameAlpha);
			}
		}
	}
}

TEST_F(GraphGestureTest, GridDotsKeepTwoPixelDiameterAcrossZoomAndDpi)
{
	view->setProperty("canvasBackground", QColor(Qt::transparent));
	view->setProperty("gridColor", QColor(Qt::black));
	for (const qreal scale : {0.25, 0.49, 0.5, 0.51, 0.73, 1.0, 2.0, 4.0})
	{
		SCOPED_TRACE(scale);
		view->setTransform(QTransform::fromScale(scale, scale));
		view->centerOn(0, 0);
		const QRect area = view->viewport()->rect();
		for (const qreal dpr : {1.0, 1.5, 2.0})
		{
			SCOPED_TRACE(dpr);
			QImage image(area.size() * dpr, QImage::Format_ARGB32_Premultiplied);
			image.setDevicePixelRatio(dpr);
			image.fill(Qt::transparent);
			{
				QPainter painter(&image);
				painter.setWorldTransform(view->viewportTransform());
				BackgroundPainter::Paint(*view, &painter, view->mapToScene(area).boundingRect());
			}
			const QPoint center = (view->viewportTransform().map(QPointF{}) * dpr).toPoint();
			const int reach = static_cast<int>(std::ceil(3 * dpr));
			double coverage = 0;
			for (int y = center.y() - reach; y <= center.y() + reach; ++y)
				for (int x = center.x() - reach; x <= center.x() + reach; ++x)
					coverage += qAlpha(image.pixel(x, y)) / 255.0;
			// Integrated alpha measures the one-pixel-radius disk despite fractional pixel phase.
			EXPECT_NEAR(coverage / (dpr * dpr), 3.14159, 0.6);
		}
	}
}

TEST_F(GraphGestureTest, ResizePassFromBothEdgesPersistsAndUndoes)
{
	Select("compose");
	auto* card = Node("compose");
	ASSERT_NE(card, nullptr);
	const auto id = card->nodeId();
	const auto original = view->Scene().nodeGeometry().size(id);
	const auto start = card->pos();
	const auto history = editor.GetHistory().undo.size();
	auto* viewport = view->viewport();
	const auto right = view->mapFromScene(card->mapToScene(QPointF(original.width() - 2, 10)));
	const auto wider = right + QPoint(60, 0);
	ASSERT_TRUE(viewport->rect().contains(right));
	ASSERT_TRUE(viewport->rect().contains(wider));
	QMouseEvent hover(QEvent::MouseMove, right, viewport->mapToGlobal(right),
		Qt::NoButton, Qt::NoButton, Qt::NoModifier);
	QApplication::sendEvent(viewport, &hover);
	EXPECT_EQ(viewport->cursor().shape(), Qt::SizeHorCursor);
	QTest::mousePress(viewport, Qt::LeftButton, {}, right);
	QTest::mouseMove(viewport, wider);
	EXPECT_EQ(view->Scene().nodeGeometry().size(id).height(), original.height());
	QTest::mouseRelease(viewport, Qt::LeftButton, {}, wider);
	editor.Edit();
	Refresh();
	ASSERT_EQ(editor.GetHistory().undo.size(), history + 1);
	const int grown = view->Scene().nodeGeometry().size(id).width();
	EXPECT_GT(grown, original.width());
	EXPECT_EQ(card->pos(), start);
	const auto left = view->mapFromScene(card->mapToScene(QPointF(2, 10)));
	const auto fartherLeft = left - QPoint(35, 0);
	ASSERT_TRUE(viewport->rect().contains(fartherLeft));
	QTest::mousePress(viewport, Qt::LeftButton, {}, left);
	QTest::mouseMove(viewport, fartherLeft);
	QTest::mouseRelease(viewport, Qt::LeftButton, {}, fartherLeft);
	editor.Edit();
	Refresh();
	ASSERT_EQ(editor.GetHistory().undo.size(), history + 2);
	const int expanded = view->Scene().nodeGeometry().size(id).width();
	EXPECT_GT(expanded, grown);
	EXPECT_NEAR(card->pos().x() + expanded, start.x() + grown, 1.0);
	EXPECT_EQ(view->Scene().nodeGeometry().size(id).height(), original.height());
	auto& data = *editor.GetRenderGraph().FindNode("compose");
	EXPECT_FLOAT_EQ(data.data.width, expanded);
	editor.GetOperations().Undo();
	Refresh();
	EXPECT_EQ(view->Scene().nodeGeometry().size(id).width(), grown);
	EXPECT_EQ(card->pos(), start);
	editor.GetOperations().Redo();
	Refresh();
	EXPECT_EQ(view->Scene().nodeGeometry().size(id).width(), expanded);
	EXPECT_NEAR(card->pos().x() + expanded, start.x() + grown, 1.0);
}

TEST_F(GraphGestureTest, DragPassOutsideKeepsPreviewAndWiresThroughReleaseAndCommit)
{
	Select("compose");
	auto* compose = Node("compose");
	ASSERT_NE(compose, nullptr);
	const QPointer<QtNodes::NodeGraphicsObject> originalCard(compose);
	const QPointF start = compose->pos();
	const auto& geometry = view->Scene().nodeGeometry();
	const auto id = compose->nodeId();
	const auto title = geometry.captionPosition(id) + geometry.captionRect(id).center();
	const QPoint from = view->mapFromScene(compose->mapToScene(title));
	const auto history = editor.GetHistory().undo.size();
	QMap<QString, QPointF> stationaryPasses;
	for (const auto& pass : editor.GetRenderGraph().nodes)
	{
		const auto name = QString::fromStdString(pass->name);
		if (name == "compose")
			continue;
		ASSERT_NE(Node(name), nullptr);
		stationaryPasses.insert(name, Node(name)->pos());
	}
	auto* viewport = view->viewport();
	ASSERT_TRUE(viewport->rect().contains(from));
	const QPoint outside(viewport->width() + 28, from.y() + 37);
	const QPoint inside(from.x() - 19, from.y() + 17);
	ASSERT_TRUE(viewport->rect().contains(inside));
	const auto anchor = view->mapToScene(from);
	// Deliver coordinates as they arrive at a viewport that holds the mouse
	// grab. This also works on offscreen platforms without a native pointer.
	auto sendMouse = [&](QEvent::Type type, QPoint pos, Qt::MouseButton button, Qt::MouseButtons buttons) {
		QMouseEvent event(type, pos, viewport->mapToGlobal(pos), button, buttons, Qt::NoModifier);
		QApplication::sendEvent(viewport, &event);
	};
	sendMouse(QEvent::MouseButtonPress, from, Qt::LeftButton, Qt::LeftButton);
	QEvent leave(QEvent::Leave);
	QApplication::sendEvent(viewport, &leave);
	for (const auto pos : {outside, inside, outside})
	{
		sendMouse(QEvent::MouseMove, pos, Qt::NoButton, Qt::LeftButton);
		const auto expected = start + view->mapToScene(pos) - anchor;
		EXPECT_LT(QLineF(expected, compose->pos()).length(), 0.01);
		ExpectWiresAtSockets(id);
	}
	const auto expectedDrop = start + view->mapToScene(outside) - anchor;
	sendMouse(QEvent::MouseButtonRelease, outside, Qt::LeftButton, Qt::NoButton);
	EXPECT_EQ(editor.GetHistory().undo.size(), history);
	EXPECT_LT(QLineF(expectedDrop, compose->pos()).length(), 0.01);
	ExpectWiresAtSockets(id);
	// An ordinary frame can still carry the old revision before the Editor
	// accepts the posted request. It must not flash the card back to its origin.
	Refresh();
	ASSERT_NE(Node("compose"), nullptr);
	EXPECT_LT(QLineF(expectedDrop, Node("compose")->pos()).length(), 0.01);
	ExpectWiresAtSockets(id);
	editor.Edit();
	Refresh();
	ASSERT_EQ(editor.GetHistory().undo.size(), history + 1);
	ASSERT_NE(Node("compose"), nullptr);
	EXPECT_EQ(Node("compose"), originalCard.data());
	ExpectWiresAtSockets(Node({})->nodeId());
	const QPointF moved = Node("compose")->pos();
	EXPECT_LT(QLineF(expectedDrop, moved).length(), 0.01);
	for (auto it = stationaryPasses.cbegin(); it != stationaryPasses.cend(); ++it)
	{
		ASSERT_NE(Node(it.key()), nullptr);
		EXPECT_EQ(Node(it.key())->pos(), it.value()) << it.key().toStdString();
	}
	ExpectWiresAtSockets(Node("compose")->nodeId());
	auto pass = std::ranges::find_if(editor.GetRenderGraph().nodes, [](const auto& node) {
		return node->name == "compose";
	});
	ASSERT_NE(pass, editor.GetRenderGraph().nodes.end());
	EXPECT_FLOAT_EQ((*pass)->data.x, moved.x());
	EXPECT_FLOAT_EQ((*pass)->data.y, moved.y());
	editor.GetOperations().Undo();
	Refresh();
	EXPECT_EQ(Node("compose")->pos(), start);
	editor.GetOperations().Redo();
	Refresh();
	EXPECT_EQ(Node("compose")->pos(), moved);
}

TEST_F(GraphGestureTest, StaleDragPreviewReturnsToSavedPositionAfterAnotherPassMoves)
{
	Select("compose");
	auto* compose = Node("compose");
	auto* fxaa = Node("fxaa");
	ASSERT_NE(compose, nullptr);
	ASSERT_NE(fxaa, nullptr);
	const QPointF original = compose->pos();
	const QPointF fxaaDrop = fxaa->pos() + QPointF(30, -25);
	const auto displayed = editor.GetRenderGraphView();
	const auto history = editor.GetHistory().undo.size();
	editor.OnUIEvent(neurus::editor::intent::MoveGraphDocumentNode{
		{displayed.projectEpoch, displayed.graph->GetObjectID(), displayed.revision},
		"fxaa", static_cast<float>(fxaaDrop.x()), static_cast<float>(fxaaDrop.y())});

	const auto id = compose->nodeId();
	const auto& geometry = view->Scene().nodeGeometry();
	const auto title = geometry.captionPosition(id) + geometry.captionRect(id).center();
	const auto from = view->mapFromScene(compose->mapToScene(title));
	const auto to = from + QPoint(-25, 30);
	auto* viewport = view->viewport();
	ASSERT_TRUE(viewport->rect().contains(from));
	ASSERT_TRUE(viewport->rect().contains(to));
	int submitted = 0;
	QObject::connect(&panel, &neurus::ShaderGraphEditor::nodeMoveRequested, [&](const auto& request) {
		EXPECT_EQ(request.target.revision, displayed.revision);
		EXPECT_EQ(request.node, "compose");
		++submitted;
	});
	QTest::mousePress(viewport, Qt::LeftButton, {}, from);
	QTest::mouseMove(viewport, to);
	QTest::mouseRelease(viewport, Qt::LeftButton, {}, to);
	ASSERT_EQ(submitted, 1);
	EXPECT_NE(compose->pos(), original);
	ExpectWiresAtSockets(id);
	EXPECT_EQ(editor.GetHistory().undo.size(), history);

	editor.Edit();
	Refresh();
	ASSERT_NE(Node("compose"), nullptr);
	ASSERT_NE(Node("fxaa"), nullptr);
	EXPECT_EQ(Node("compose")->pos(), original);
	EXPECT_EQ(Node("fxaa")->pos(), fxaaDrop);
	ExpectWiresAtSockets(Node("compose")->nodeId());
	ExpectWiresAtSockets(Node("fxaa")->nodeId());
	EXPECT_EQ(editor.GetHistory().undo.size(), history + 1);
	for (const auto& pass : editor.GetRenderGraph().nodes)
	{
		if (pass->name == "compose")
			EXPECT_EQ(QPointF(pass->data.x, pass->data.y), original);
		if (pass->name == "fxaa")
			EXPECT_EQ(QPointF(pass->data.x, pass->data.y), fxaaDrop);
	}
}

TEST_F(GraphGestureTest, ContextMenuRenamesNodeAndSocketLabelsWithoutChangingEndpoints)
{
	using QtNodes::PortType;
	const auto hash = editor.GetRenderGraph().Hash();
	const auto transform = view->transform();
	const auto position = Node("fxaa")->pos();
	const auto history = editor.GetHistory().undo.size();
	for (const auto side : {PortType::None, PortType::In, PortType::Out})
	{
		auto* node = Node("fxaa");
		const auto point = side == PortType::None ? view->mapFromScene(node->mapToScene(QPointF(25, 12)))
		                                         : Socket("fxaa", side, true);
		ChooseContextAction(point, "renameGraphLabel");
		auto* dialog = panel.findChild<QInputDialog*>();
		ASSERT_NE(dialog, nullptr);
		ASSERT_TRUE(dialog->isVisible());
		dialog->setTextValue("Friendly name");
		dialog->accept();
		editor.Edit();
		Refresh();
		QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
		node = Node("fxaa");
		ASSERT_NE(node, nullptr);
		const auto& model = view->Scene().graphModel();
		const auto caption = side == PortType::None ? model.nodeData(node->nodeId(), QtNodes::NodeRole::Caption)
			: model.portData(node->nodeId(), side, 0, QtNodes::PortRole::Caption);
		EXPECT_EQ(caption.toString(), "Friendly name");
		EXPECT_EQ(node->pos(), position);
		ExpectWiresAtSockets(node->nodeId());
	}
	EXPECT_EQ(editor.GetHistory().undo.size(), history + 3);
	EXPECT_EQ(editor.GetRenderGraph().Hash(), hash);
	EXPECT_EQ(view->transform(), transform);
	ChooseContextAction(Socket("fxaa", PortType::Out, true), "resetGraphLabel");
	editor.Edit();
	Refresh();
	const auto* fxaa = editor.GetRenderGraph().FindNode("fxaa");
	ASSERT_NE(fxaa, nullptr);
	EXPECT_TRUE(fxaa->data.outputAliases.empty());
	editor.GetOperations().Undo();
	Refresh();
	EXPECT_EQ(fxaa->data.outputAliases.at("outputFXAA"), "Friendly name");
	Drag(Socket("compose", PortType::Out), Socket({}, PortType::In));
	EXPECT_EQ(editor.GetRenderGraph().sceneOutputs.at("color").node, "compose");
	Drag(Socket("fxaa", PortType::Out), Socket({}, PortType::In));
	EXPECT_EQ(editor.GetRenderGraph().sceneOutputs.at("color").node, "fxaa");
}

TEST_F(GraphGestureTest, CancelledOrStaleRenameDialogDoesNotEditTheGraph)
{
	const auto history = editor.GetHistory().undo.size();
	ChooseContextAction(Socket("fxaa", QtNodes::PortType::In, true), "renameGraphLabel");
	auto* dialog = panel.findChild<QInputDialog*>();
	ASSERT_NE(dialog, nullptr);
	dialog->setTextValue("Cancelled label");
	dialog->reject();
	editor.Edit();
	EXPECT_EQ(editor.GetHistory().undo.size(), history);
	QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
	ChooseContextAction(Socket("fxaa", QtNodes::PortType::In), "renameGraphLabel");
	dialog = panel.findChild<QInputDialog*>();
	ASSERT_NE(dialog, nullptr);
	editor.NewScene();
	Refresh();
	EXPECT_FALSE(dialog->isVisible());
	editor.Edit();
	EXPECT_FALSE(editor.GetRenderGraphView().graph);
}

TEST_F(GraphGestureTest, BypassesFxaaDisconnectsItsInputAndRestoresBothWires)
{
	Select("compose");
	using QtNodes::PortType;
	const auto history = editor.GetHistory().undo.size();
	Drag(Socket("compose", PortType::Out), Socket({}, PortType::In));
	const auto& graph = editor.GetRenderGraph();
	ASSERT_EQ(graph.sceneOutputs.at("color").node, "compose");
	EXPECT_FALSE(graph.ActiveNodes().contains("fxaa"));
	EXPECT_EQ(editor.GetHistory().undo.size(), history + 1);

	// Open the input label's context menu, then choose its disconnect action.
	const auto label = Socket("fxaa", PortType::In, true);
	auto* viewport = view->viewport();
	ASSERT_TRUE(viewport->rect().contains(label));
	QContextMenuEvent context(QContextMenuEvent::Mouse, label, viewport->mapToGlobal(label));
	QApplication::sendEvent(viewport, &context);
	auto* menu = qobject_cast<QMenu*>(QApplication::activePopupWidget());
	ASSERT_NE(menu, nullptr);
	const auto actions = menu->actions();
	const auto disconnect = std::ranges::find_if(actions, [](auto* action) {
		return action->isEnabled() && action->objectName() == "disconnectGraphSocket";
	});
	ASSERT_NE(disconnect, actions.end());
	QTest::mouseClick(menu, Qt::LeftButton, {}, menu->actionGeometry(*disconnect).center());
	editor.Edit();
	Refresh();
	const auto* fxaa = graph.FindNode("fxaa");
	ASSERT_NE(fxaa, nullptr);
	const auto* input = fxaa->FindInput("gInput");
	ASSERT_NE(input, nullptr);
	ASSERT_FALSE(input->IsConnected());
	EXPECT_EQ(editor.GetHistory().undo.size(), history + 2);

	Drag(Socket("fxaa", PortType::In), Socket("compose", PortType::Out));
	ASSERT_TRUE(input->IsConnected());
	Drag(Socket("fxaa", PortType::Out), Socket({}, PortType::In));
	EXPECT_EQ(graph.sceneOutputs.at("color").node, "fxaa");
	EXPECT_TRUE(graph.ActiveNodes().contains("fxaa"));
	EXPECT_EQ(editor.GetHistory().undo.size(), history + 5); // Selecting FXAA is one additional undo step.

	editor.GetOperations().Undo();
	Refresh();
	EXPECT_EQ(graph.sceneOutputs.at("color").node, "compose");
	editor.GetOperations().Redo();
	Refresh();
	EXPECT_EQ(graph.sceneOutputs.at("color").node, "fxaa");
}

TEST_F(GraphGestureTest, CancelledAndIncompatibleDropsKeepTheCommittedColorWire)
{
	Select("compose");
	using QtNodes::PortType;
	const auto history = editor.GetHistory().undo.size();
	auto* viewport = view->viewport();
	const auto from = Socket("compose", PortType::Out);
	const auto color = Socket({}, PortType::In);
	QTest::mousePress(viewport, Qt::LeftButton, {}, from);
	QTest::mouseMove(viewport, color);
	QTest::keyClick(view, Qt::Key_Escape);
	QTest::mouseRelease(viewport, Qt::LeftButton, {}, color);
	editor.Edit();
	Refresh();
	EXPECT_EQ(editor.GetHistory().undo.size(), history);
	EXPECT_TRUE(editor.GetRenderGraphView().editError.empty());
	EXPECT_EQ(editor.GetRenderGraph().sceneOutputs.at("color").node, "fxaa");

	// The shadow depth bundle is an ordering token; the scene needs a color image.
	Drag(Socket("shadow_depth", PortType::Out), Socket({}, PortType::In));
	EXPECT_FALSE(editor.GetRenderGraphView().editError.empty());
	EXPECT_EQ(editor.GetHistory().undo.size(), history + 1); // The attempted wire selected Shadow Depth.
	EXPECT_EQ(editor.GetRenderGraph().sceneOutputs.at("color").node, "fxaa");
	ASSERT_NE(Node("fxaa"), nullptr);
	ASSERT_NE(Node({}), nullptr);
	EXPECT_TRUE(view->Scene().graphModel().connectionExists({Node("fxaa")->nodeId(), 0, Node({})->nodeId(), 0}));
	Drag(Socket("compose", PortType::Out), Socket({}, PortType::In));
	EXPECT_TRUE(editor.GetRenderGraphView().editError.empty());
	EXPECT_EQ(editor.GetRenderGraph().sceneOutputs.at("color").node, "compose");
}

} // namespace

TEST(NodeEditorPanelTest, MissingProjectGraphOffersCreationForTheDisplayedProject)
{
	neurus::RenderGraphData authored;
	neurus::ShaderGraphEditor panel;
	neurus::UIContext ctx;
	ctx.renderGraph.projectEpoch = 23;
	panel.Refresh(ctx);

	auto* create = panel.findChild<QPushButton*>("createRenderGraphButton");
	auto* canvas = panel.findChild<QGraphicsView*>("renderGraphCanvas");
	ASSERT_NE(create, nullptr);
	ASSERT_NE(canvas, nullptr);
	EXPECT_TRUE(create->isVisibleTo(&panel));
	EXPECT_FALSE(canvas->isVisibleTo(&panel));

	std::vector<std::uint64_t> requests;
	QObject::connect(&panel, &neurus::ShaderGraphEditor::createRequested,
	                 [&](const neurus::editor::intent::CreateGraphDocument& request) {
		                 requests.push_back(request.projectEpoch);
	                 });
	create->click();
	ASSERT_EQ(requests.size(), 1u);
	EXPECT_EQ(requests.front(), ctx.renderGraph.projectEpoch);
	EXPECT_FALSE(canvas->isVisibleTo(&panel));

	ctx.renderGraph.graph = &authored;
	++ctx.renderGraph.revision;
	panel.Refresh(ctx);
	EXPECT_TRUE(canvas->isVisibleTo(&panel));
	EXPECT_FALSE(create->isVisibleTo(&panel));
}

TEST(NodeEditorPanelTest, ShowsDocumentWiresAndSceneOutputsAndRefreshesOnEdit)
{
	neurus::RenderGraphData graph;
	auto* source = graph.AddNode("first", neurus::CPUNode::ForKind("GeometryPass"));
	auto* target = graph.AddNode("second", neurus::CPUNode::ForKind("FXAAPass"));
	target->data.x = 250.f;
	target->data.y = -30.f;
	auto* albedo = source->AddOutput("gAlbedo");
	albedo->data = {albedo->name, neurus::PortDirection::Output, "vec4"};
	auto* input = target->AddInput("gInput");
	input->data = {input->name, neurus::PortDirection::Input, "sampler2D"};
	auto* color = target->AddOutput("outputFXAA");
	color->data = {color->name, neurus::PortDirection::Output, "vec4"};
	ASSERT_TRUE(graph.Connect(albedo, input));
	graph.sceneOutputs["color"] = {target->name, color->name};

	neurus::UIContext ctx;
	ctx.renderGraph.graph = &graph;
	neurus::ShaderGraphEditor panel;
	panel.Refresh(ctx);
	auto* view = panel.findChild<QGraphicsView*>("renderGraphCanvas");
	ASSERT_NE(view, nullptr);
	ASSERT_NE(view->scene(), nullptr);
	auto* first = FindGraphNode(view->scene(), "first");
	ASSERT_NE(first, nullptr);
	auto* second = FindGraphNode(view->scene(), "second");
	ASSERT_NE(second, nullptr);
	EXPECT_EQ(first->pos(), QPointF(0, 0));
	EXPECT_EQ(second->pos(), QPointF(250, -30));
	EXPECT_NE(FindGraphNode(view->scene(), QString()), nullptr);
	const auto itemCount = view->scene()->items().size();

	first->setSelected(true);
	QTest::keyClick(view, Qt::Key_Delete);
	panel.Refresh(ctx);
	EXPECT_EQ(FindGraphNode(view->scene(), "first"), first);
	EXPECT_EQ(view->scene()->items().size(), itemCount);

	// A frame can replace both kinds of wire while retaining the same nodes.
	graph.sceneOutputs.clear();
	graph.Disconnect(albedo, input);
	target->data.x = 0.f;
	target->data.y = 0.f;
	++ctx.renderGraph.revision;
	panel.Refresh(ctx);
	EXPECT_EQ(view->scene()->items().size(), itemCount - 2);
	second = FindGraphNode(view->scene(), "second");
	ASSERT_NE(second, nullptr);
	EXPECT_EQ(second->pos(), QPointF(0, 0));
}

TEST(NodeEditorPanelTest, AddPopupBeforeGraphCreationCarriesTheDisplayedTarget)
{
	neurus::ShaderGraphEditor panel;
	neurus::UIContext context;
	context.renderGraph.projectEpoch = 23;
	context.renderGraph.revision = 7;
	panel.Refresh(context);
	std::vector<neurus::editor::intent::AddGraphDocumentNode> requests;
	QObject::connect(&panel, &neurus::ShaderGraphEditor::nodeAddRequested,
	                 [&](const auto& request) { requests.push_back(request); });
	panel.resize(600, 400);
	panel.show();
	QT_IGNORE_DEPRECATIONS(QApplication::setActiveWindow(&panel);)
	ASSERT_EQ(QApplication::activeWindow(), &panel);
	panel.setFocus();
	QCoreApplication::processEvents();
	ASSERT_TRUE(panel.hasFocus());
	QTest::keyClick(&panel, Qt::Key_A, Qt::ShiftModifier);
	QCoreApplication::processEvents();
	auto* menu = qobject_cast<QMenu*>(QApplication::activePopupWidget());
	ASSERT_NE(menu, nullptr);
	EXPECT_TRUE(requests.empty());
	QTest::mouseClick(menu, Qt::LeftButton, {}, menu->actionGeometry(menu->actions().front()).center());
	QCoreApplication::processEvents();
	ASSERT_EQ(requests.size(), 1u);
	EXPECT_EQ(requests.front().target.projectEpoch, 23u);
	EXPECT_EQ(requests.front().target.graphUid, 0);
	EXPECT_EQ(requests.front().target.revision, 7u);
	EXPECT_EQ(requests.front().x, 0.0f);
	EXPECT_EQ(requests.front().y, 0.0f);
}

TEST(NodeEditorPanelTest, PluginExportsOfferOnlyGraphTemplatesWithCapturedCatalog)
{
	using namespace neurus;
	ShaderGraphEditor panel;
	UIContext context;
	context.renderGraph.projectEpoch = 23;
	context.renderGraph.revision = 7;
	plugin::CatalogSnapshot catalog;
	catalog.generation = 42;
	plugin::PluginDescriptor owner;
	owner.nameSpace = "tools";
	owner.activeEnabled = true;
	owner.exports = {
		{"tools:Bloom", 31, "neurus::RenderGraphNodeData", "passes.json"},
		{"tools:Film", 32, "neurus::RenderGraphData", "graphs.json"},
		{"tools:Material", 33, "neurus::MaterialData", "materials.json"}
	};
	catalog.plugins.push_back(owner);
	owner.nameSpace = "disabled";
	owner.activeEnabled = false;
	owner.exports = {{"disabled:Hidden", 34, "neurus::RenderGraphNodeData", "passes.json"}};
	catalog.plugins.push_back(owner);
	context.documentPlugins = &catalog;
	panel.Refresh(context);

	std::vector<editor::intent::AddGraphDocumentTemplate> additions;
	std::vector<editor::intent::ApplyGraphDocumentTemplate> applications;
	QObject::connect(&panel, &ShaderGraphEditor::templateAddRequested,
	                 [&](const auto& request) { additions.push_back(request); });
	QObject::connect(&panel, &ShaderGraphEditor::templateApplyRequested,
	                 [&](const auto& request) { applications.push_back(request); });
	panel.resize(600, 400);
	panel.show();
	QT_IGNORE_DEPRECATIONS(QApplication::setActiveWindow(&panel);)
	ASSERT_EQ(QApplication::activeWindow(), &panel);
	panel.setFocus();
	QCoreApplication::processEvents();
	ASSERT_TRUE(panel.hasFocus());
	QTest::keyClick(&panel, Qt::Key_A, Qt::ShiftModifier);
	QCoreApplication::processEvents();
	auto* menu = qobject_cast<QMenu*>(QApplication::activePopupWidget());
	ASSERT_NE(menu, nullptr);
	auto* plugins = menu->actions().at(2)->menu();
	auto* graphs = menu->actions().at(3)->menu();
	ASSERT_NE(plugins, nullptr);
	ASSERT_NE(graphs, nullptr);
	ASSERT_EQ(plugins->actions().size(), 1);
	ASSERT_EQ(graphs->actions().size(), 1);
	auto* passes = plugins->actions().front()->menu();
	auto* graphTemplates = graphs->actions().front()->menu();
	ASSERT_NE(passes, nullptr);
	ASSERT_NE(graphTemplates, nullptr);
	ASSERT_EQ(passes->actions().size(), 1);
	ASSERT_EQ(graphTemplates->actions().size(), 1);
	EXPECT_EQ(passes->actions().front()->text(), QStringLiteral("Bloom"));
	EXPECT_EQ(graphTemplates->actions().front()->text(), QStringLiteral("Film"));
	plugin::CatalogSnapshot live;
	live.generation = 43;
	context.plugins = &live;
	panel.Refresh(context); // An unrelated live refresh must not replace the open document menu.
	EXPECT_EQ(QApplication::activePopupWidget(), menu);
	passes->actions().front()->trigger();
	graphTemplates->actions().front()->trigger();
	ASSERT_EQ(additions.size(), 1u);
	ASSERT_EQ(applications.size(), 1u);
	EXPECT_EQ(additions.front().qualifiedId, "tools:Bloom");
	EXPECT_TRUE(additions.front().id.empty());
	EXPECT_EQ(additions.front().catalogGeneration, 42u);
	EXPECT_EQ(additions.front().target.projectEpoch, 23u);
	EXPECT_EQ(additions.front().target.graphUid, 0);
	EXPECT_EQ(additions.front().target.revision, 7u);
	EXPECT_EQ(additions.front().x, 0.f);
	EXPECT_EQ(additions.front().y, 0.f);
	EXPECT_EQ(applications.front().qualifiedId, "tools:Film");
	EXPECT_EQ(applications.front().catalogGeneration, 42u);
	EXPECT_EQ(applications.front().target.projectEpoch, 23u);
	EXPECT_EQ(applications.front().target.graphUid, 0);
	EXPECT_EQ(applications.front().target.revision, 7u);
	menu->close();
}

TEST(ShaderComputationEditorTest, DoubleClickOpensCalleeSubgraph)
{
	using namespace neurus;
	ShaderUnit unit;
	auto graph = std::make_shared<ShaderGraphData>();
	graph->functions = {{"helper()", "helper", "float"}, {"main()", "main", "void"}};
	const auto addNode = [&](const std::string& id, const std::string& function,
		ShaderNodeKind kind, const std::string& operation) {
		ShaderComputationNode node;
		node.id = id;
		node.function = function;
		node.kind = kind;
		node.operation = operation;
		node.type = "float";
		graph->AddNode(id, std::move(node));
	};
	addNode("call", "main()", ShaderNodeKind::FunctionCall, "helper");
	addNode("callerValue", "main()", ShaderNodeKind::Constant, {});
	addNode("returnValue", "helper()", ShaderNodeKind::Constant, {});
	InitializeShaderGraphLayout(*graph);
	unit.graph = graph;

	ShaderComputationEditor editor;
	editor.resize(900, 560);
	editor.show();
	editor.SetDocument(unit, {}, ShaderType::FRAGMENT, 1, true, true);
	QCoreApplication::processEvents();
	auto* functions = editor.findChild<QComboBox*>("shaderGraphFunctionCombo");
	auto* canvas = editor.findChild<NodeEditor*>("shaderComputationCanvas");
	ASSERT_NE(functions, nullptr);
	ASSERT_NE(canvas, nullptr);
	auto& scene = canvas->Scene();
	auto& model = static_cast<ShaderComputationModel&>(scene.graphModel());

	bool edited = false;
	QObject::connect(&editor, &ShaderComputationEditor::editRequested, &editor, [&] { edited = true; });
	const auto doubleClickNode = [&](const std::string& id) {
		const auto nodeId = model.FindNode(id);
		auto* card = scene.nodeGraphicsObject(nodeId);
		ASSERT_NE(card, nullptr);
		const auto header = QPointF(scene.nodeGeometry().size(nodeId).width() / 2.0, 8);
		const auto position = canvas->mapFromScene(card->mapToScene(header));
		ASSERT_TRUE(canvas->viewport()->rect().contains(position));
		QTest::mouseDClick(canvas->viewport(), Qt::LeftButton, {}, position);
		QCoreApplication::processEvents();
	};

	EXPECT_EQ(functions->currentData().toString(), QString("main()"));
	EXPECT_EQ(model.FindNode("returnValue"), QtNodes::InvalidNodeId);
	doubleClickNode("callerValue");
	EXPECT_EQ(functions->currentData().toString(), QString("main()"));

	doubleClickNode("call");
	EXPECT_EQ(functions->currentData().toString(), QString("helper()"));
	EXPECT_EQ(model.FindNode("call"), QtNodes::InvalidNodeId);
	EXPECT_NE(model.FindNode("returnValue"), QtNodes::InvalidNodeId);
	EXPECT_FALSE(edited);
}

TEST(ShaderComputationEditorTest, WidthEdgeChangesOnlyWidthAndSubmitsOneLayoutEdit)
{
	using namespace neurus;
	ShaderUnit unit;
	auto graph = std::make_shared<ShaderGraphData>();
	graph->functions = {{"main()", "main", "void"}};
	ShaderComputationNode value;
	value.id = "gain";
	value.function = "main()";
	value.kind = ShaderNodeKind::Constant;
	value.type = "float";
	value.value = "1.0";
	value.variableTag = "gain";
	auto* node = graph->AddNode("gain", value);
	auto* source = node->AddOutput("Value");
	source->data = {"value", "float", {}, {}, false};
	value.id = "sum";
	value.kind = ShaderNodeKind::Math;
	value.operation = "Add";
	value.variableTag.clear();
	auto* sum = graph->AddNode("sum", value);
	auto* input = sum->AddInput("A");
	input->data = {"a", "float", {}, {}, false};
	ASSERT_TRUE(graph->Connect(source, input));
	InitializeShaderGraphLayout(*graph);
	unit.graph = graph;
	ShaderComputationEditor editor;
	editor.resize(900, 560);
	editor.show();
	editor.SetDocument(unit, {}, ShaderType::FRAGMENT, 1, false, true);
	QCoreApplication::processEvents();
	auto* canvas = editor.findChild<NodeEditor*>("shaderComputationCanvas");
	ASSERT_NE(canvas, nullptr);
	auto& scene = canvas->Scene();
	auto& model = static_cast<ShaderComputationModel&>(scene.graphModel());
	const auto id = model.FindNode("gain");
	ASSERT_NE(id, QtNodes::InvalidNodeId);
	const auto sumId = model.FindNode("sum");
	ASSERT_NE(sumId, QtNodes::InvalidNodeId);
	const auto sumPosition = model.nodeData(sumId, QtNodes::NodeRole::Position).toPointF();
	EXPECT_GT(sumPosition.x(), model.nodeData(id, QtNodes::NodeRole::Position).toPointF().x());
	auto* card = scene.nodeGraphicsObject(id);
	ASSERT_NE(card, nullptr);
	EXPECT_EQ(model.nodeData(id, QtNodes::NodeRole::Label).toString(), QString("Constant"));
	const int width = model.NodeWidth(id);
	const int height = scene.nodeGeometry().size(id).height();
	std::vector<editor::intent::EditEditorShaderGraph> edits;
	QObject::connect(&editor, &ShaderComputationEditor::editRequested, &editor,
		[&](const auto& edit) { edits.push_back(edit); });
	const QPoint edge = canvas->mapFromScene(card->mapToScene(QPointF(width - 2, 10)));
	ASSERT_TRUE(canvas->viewport()->rect().contains(edge));
	const QPoint drop = edge + QPoint(70, 0);
	ASSERT_TRUE(canvas->viewport()->rect().contains(drop));
	QMouseEvent hover(QEvent::MouseMove, edge, canvas->viewport()->mapToGlobal(edge),
		Qt::NoButton, Qt::NoButton, Qt::NoModifier);
	QApplication::sendEvent(canvas->viewport(), &hover);
	EXPECT_EQ(canvas->viewport()->cursor().shape(), Qt::SizeHorCursor);
	QTest::mousePress(canvas->viewport(), Qt::LeftButton, {}, edge);
	QTest::mouseMove(canvas->viewport(), drop);
	EXPECT_EQ(scene.nodeGeometry().size(id).height(), height);
	QTest::mouseRelease(canvas->viewport(), Qt::LeftButton, {}, drop);
	ASSERT_EQ(edits.size(), 1u);
	EXPECT_EQ(edits.front().edit.kind, ShaderGraphEditKind::Resize);
	EXPECT_EQ(edits.front().edit.node, "gain");
	EXPECT_GT(edits.front().edit.width, width);
	graph->Find("gain")->data.width = edits.front().edit.width;
	editor.SetDocument(unit, {}, ShaderType::FRAGMENT, 2, false, false);
	EXPECT_EQ(model.NodeWidth(model.FindNode("gain")), static_cast<int>(edits.front().edit.width));
	EXPECT_EQ(scene.nodeGeometry().size(model.FindNode("gain")).height(), height);
	EXPECT_EQ(model.nodeData(model.FindNode("sum"), QtNodes::NodeRole::Position).toPointF(), sumPosition);
	graph->Find("gain")->data.x = 40.0f;
	graph->Find("gain")->data.y = 30.0f;
	graph->Find("gain")->data.positioned = true;
	editor.SetDocument(unit, {}, ShaderType::FRAGMENT, 3, false, false);
	EXPECT_EQ(model.nodeData(model.FindNode("sum"), QtNodes::NodeRole::Position).toPointF(), sumPosition);
	ShaderComputationEditor reopened;
	reopened.SetDocument(unit, {}, ShaderType::FRAGMENT, 3, false, true);
	auto* reopenedCanvas = reopened.findChild<NodeEditor*>("shaderComputationCanvas");
	ASSERT_NE(reopenedCanvas, nullptr);
	auto& reopenedModel = static_cast<ShaderComputationModel&>(reopenedCanvas->Scene().graphModel());
	EXPECT_EQ(reopenedModel.nodeData(reopenedModel.FindNode("sum"), QtNodes::NodeRole::Position).toPointF(), sumPosition);
}
