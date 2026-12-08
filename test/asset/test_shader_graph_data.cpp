#include "asset/data/shader/ShaderGraphData.hpp"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

namespace {
using namespace neurus;

TEST(ShaderGraphDataTest, RoundTripPreservesIdentityLayoutAndIncompleteInputs)
{
	ShaderGraphData graph;
	graph.stage = ShaderType::FRAGMENT;
	graph.nextId = 12;
	auto* value = graph.AddNode("display name", ShaderComputationNode{});
	value->data.id = "n1";
	value->data.kind = ShaderNodeKind::Constant;
	value->data.value = "0.25";
	value->data.type = "float";
	value->data.x = 42.0f;
	value->data.y = -16.0f;
	value->data.positioned = true;
	auto* result = value->AddOutput("renamable label");
	result->data = {"value-result", "float", "result", {}, false};
	auto* math = graph.AddNode("Multiply", ShaderComputationNode{});
	math->data.id = "n2";
	math->data.kind = ShaderNodeKind::Math;
	math->data.operation = "Multiply";
	auto* left = math->AddInput("A");
	left->data = {"operand-a", "float", "left", {}, false};
	math->AddInput("B")->data = {"operand-b", "float", "right", {}, false};
	ASSERT_TRUE(graph.Connect(result, left));

	const auto saved = graph.Serialize();
	const auto restored = ShaderGraphData::Deserialize(saved);
	ASSERT_TRUE(restored);
	EXPECT_EQ(restored->Serialize(), saved);
	EXPECT_EQ(restored->stage, ShaderType::FRAGMENT);
	EXPECT_EQ(restored->nextId, 12u);
	const auto* restoredValue = restored->Find("n1");
	const auto* restoredMath = restored->Find("n2");
	ASSERT_NE(restoredValue, nullptr);
	ASSERT_NE(restoredMath, nullptr);
	EXPECT_EQ(restoredValue->id, "n1");
	EXPECT_EQ(restoredValue->outputs[0]->id, "value-result");
	EXPECT_EQ(restoredMath->inputs[0]->id, "operand-a");
	EXPECT_EQ(restoredValue->data.x, 42.0f);
	EXPECT_EQ(restoredValue->data.y, -16.0f);
	EXPECT_EQ(restoredMath->inputs[0]->incoming.from, restoredValue->outputs[0].get());
	EXPECT_FALSE(restoredMath->inputs[1]->IsConnected());
	// A clone owns its endpoints; it must not retain pointers into the original graph.
	EXPECT_NE(restoredMath->inputs[0]->incoming.from, result);
}

TEST(ShaderGraphDataTest, NodeValueRestoresIndependentNodeAndIncidentLinks)
{
	ShaderGraphData graph;
	auto* source = graph.AddNode("source", ShaderComputationNode{});
	source->data.id = "source";
	source->AddOutput("value")->data = {"out", "float", {}, {}, false};
	auto* sink = graph.AddNode("sink", ShaderComputationNode{});
	sink->data.id = "sink";
	sink->AddInput("value")->data = {"in", "float", {}, {}, false};
	ASSERT_TRUE(graph.Connect(source->outputs[0].get(), sink->inputs[0].get()));

	const auto saved = graph.NodeValue("source");
	ASSERT_TRUE(saved && saved->node);
	EXPECT_EQ(saved->index, 0u);
	EXPECT_EQ(saved->node->name, "source");
	EXPECT_EQ(saved->node->outputs[0]->data.id, "out");
	EXPECT_EQ(saved->node->outputs[0]->FanOut(), 0u);
	source->name = "changed";
	source->outputs[0]->data.type = "vec4";
	EXPECT_EQ(saved->node->name, "source");
	EXPECT_EQ(saved->node->outputs[0]->data.type, "float");

	graph.SetNodeValue("source", std::nullopt);
	EXPECT_FALSE(sink->inputs[0]->IsConnected());
	graph.SetNodeValue("source", saved);
	ASSERT_EQ(graph.nodes.size(), 2u);
	EXPECT_EQ(graph.nodes.front()->name, "source");
	EXPECT_EQ(sink->inputs[0]->incoming.from, graph.nodes.front()->outputs[0].get());
}

TEST(ShaderGraphDataTest, RejectsAmbiguousNodeIdentityAndDanglingConnections)
{
	ShaderGraphData graph;
	auto* source = graph.AddNode("source", ShaderComputationNode{});
	source->data.id = "source";
	source->AddOutput("value")->data = {"out", "float", {}, {}, false};
	auto* sink = graph.AddNode("sink", ShaderComputationNode{});
	sink->data.id = "sink";
	sink->AddInput("value")->data = {"in", "float", {}, {}, false};
	ASSERT_TRUE(graph.Connect(source->outputs[0].get(), sink->inputs[0].get()));
	auto record = nlohmann::json::parse(graph.Serialize());
	record["nodes"][1]["data"]["id"] = "source";
	EXPECT_THROW(ShaderGraphData::Deserialize(record.dump()), std::invalid_argument);
	record = nlohmann::json::parse(graph.Serialize());
	record["nodes"][1]["inputs"][0]["source"][1] = "deleted-socket";
	EXPECT_THROW(ShaderGraphData::Deserialize(record.dump()), std::invalid_argument);
}

TEST(ShaderGraphDataTest, RejectsOutdatedSchema)
{
	ShaderGraphData graph;
	auto record = nlohmann::json::parse(graph.Serialize());
	for (const int schema : {1, 2})
	{
		record["schema"] = schema;
		EXPECT_THROW(ShaderGraphData::Deserialize(record.dump()), std::invalid_argument);
	}
}
}
