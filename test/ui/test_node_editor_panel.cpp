#include "ui/panels/ShaderGraphEditor.hpp"

#include "asset/data/RenderGraphData.hpp"
#include "editor/events/GraphDocumentEvents.hpp"

#include <QGraphicsItem>
#include <QGraphicsScene>
#include <QGraphicsView>
#include <QPushButton>
#include <QtTest/QTest>
#include <gtest/gtest.h>

namespace {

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
	                 [&](const neurus::GraphDocumentCreateRequested& request) {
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
	auto* source = graph.AddNode("first", {"GeometryPass"});
	auto* target = graph.AddNode("second", {"FXAAPass"});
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
	EXPECT_NE(first->pos(), second->pos());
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
	++ctx.renderGraph.revision;
	panel.Refresh(ctx);
	EXPECT_EQ(view->scene()->items().size(), itemCount - 2);
	EXPECT_NE(FindGraphNode(view->scene(), "second"), nullptr);
}
