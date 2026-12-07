#include "shader/ShaderAstBackend.hpp"
#include "shader/ShaderGraphTranslator.hpp"

#include <gtest/gtest.h>
#include <algorithm>
#include <nlohmann/json.hpp>
#include <map>
#include <set>

namespace neurus {
namespace {
const ShaderGraphData::NodeType* kind(const ShaderGraphData& graph, ShaderNodeKind kind)
{
	for (const auto& node : graph.nodes) if (node->data.kind == kind) return node.get();
	return nullptr;
}
}

TEST(ShaderGraphTranslatorTest, FusesBlockFieldsAndConnectsComputedOutput)
{
	const auto ast = ShaderAstBackend::Parse(R"(#version 450
layout(location=0) in vec3 position;
layout(location=0) out vec3 world;
layout(push_constant) uniform PC { mat4 model; vec4 tint; } pc;
void main(){ vec4 p = pc.model * vec4(position,1.0); world = p.xyz * pc.tint.rgb; gl_Position = p; }
)");
	ASSERT_TRUE(ast.error.empty()) << ast.error;
	const auto translated = ShaderGraphTranslator::ToGraph(ast, ShaderType::VERTEX);
	ASSERT_TRUE(translated.graph);
	ASSERT_TRUE(translated.graph->functions.front().editable) << translated.graph->functions.front().diagnostic;
	int blocks = 0, selections = 0;
	for (const auto& node : translated.graph->nodes)
	{
		if (node->data.kind == ShaderNodeKind::Input)
		{
			++blocks;
			EXPECT_EQ(node->outputs.size(), 4u);
			EXPECT_TRUE(std::ranges::any_of(node->outputs, [](const auto& socket) {
				return socket->data.semantic == "pc.model";
			}));
			EXPECT_TRUE(std::ranges::any_of(node->outputs, [](const auto& socket) {
				return socket->data.semantic == "pc.tint";
			}));
		}
		if (node->data.kind == ShaderNodeKind::PickDimension) ++selections;
		if (node->data.kind == ShaderNodeKind::Output)
		{
			EXPECT_TRUE(node->outputs.empty());
			ASSERT_EQ(node->inputs.size(), 2u);
			for (const auto& socket : node->inputs) EXPECT_NE(socket->incoming.from, nullptr);
		}
	}
	EXPECT_EQ(blocks, 1);
	EXPECT_EQ(selections, 2);
	const auto generated = ShaderGraphTranslator::ToAST(*translated.graph);
	ASSERT_TRUE(generated.Ok()) << (generated.diagnostics.empty() ? generated.ast.error : generated.diagnostics.front());
	EXPECT_NE(generated.ast.source.find("gl_Position"), std::string::npos);
}

TEST(ShaderGraphTranslatorTest, GroupsInputSourcesAndFoldsOnlyUnnamedLiterals)
{
	const auto ast = ShaderAstBackend::Parse(R"(#version 450
layout(location=0) in float x;
layout(location=0) out float result;
struct Material { float gain; };
layout(set=1,binding=3) uniform Material material;
layout(set=1,binding=2) uniform Camera { float gain; } camera;
layout(push_constant) uniform Parameters { float offset; } pc;
void main(){ float named = 0.75; result = x * camera.gain + material.gain + pc.offset + 0.25 + named; }
)");
	ASSERT_TRUE(ast.error.empty()) << ast.error;
	auto imported = ShaderGraphTranslator::ToGraph(ast, ShaderType::FRAGMENT);
	ASSERT_TRUE(imported.graph);
	ASSERT_TRUE(imported.graph->functions.front().editable) << imported.graph->functions.front().diagnostic;
	const auto* source = kind(*imported.graph, ShaderNodeKind::Input);
	ASSERT_NE(source, nullptr);
	std::map<std::string, std::pair<std::string, std::string>> inputs;
	for (const auto& socket : source->outputs)
		inputs[socket->data.semantic] = {socket->data.sourceStorage, socket->data.sourceDeclaration};
	EXPECT_EQ(inputs.at("camera.gain").first, "Uniform Buffer");
	EXPECT_EQ(inputs.at("material.gain").first, "Uniform");
	EXPECT_EQ(inputs.at("pc.offset").first, "Push Constants");
	EXPECT_EQ(inputs.at("x").first, "Input");
	EXPECT_NE(inputs.at("camera.gain").second, inputs.at("pc.offset").second);
	bool named = false, inlineValue = false;
	std::string inlineNode, inlineSocket;
	for (const auto& node : imported.graph->nodes)
	{
		if (node->data.kind == ShaderNodeKind::Constant)
		{
			EXPECT_NE(node->data.value, "0.25");
			if (node->data.value == "0.75") named = node->data.properties.contains("named");
		}
		for (const auto& input : node->inputs)
			if (input->data.defaultValue == "0.25")
			{
				inlineValue = true;
				EXPECT_EQ(input->incoming.from, nullptr);
				inlineNode = node->data.id;
				inlineSocket = input->data.id;
			}
	}
	EXPECT_TRUE(named);
	ASSERT_TRUE(inlineValue);
	const auto restored = ShaderGraphData::Deserialize(imported.graph->Serialize());
	ASSERT_NE(restored, nullptr);
	EXPECT_EQ(*restored, *imported.graph);
	std::string error;
	ASSERT_TRUE(ShaderGraphTranslator::SetParameter(*restored, inlineNode, "default:" + inlineSocket, "0.5", &error))
		<< error;
	const auto generated = ShaderGraphTranslator::ToAST(*restored);
	ASSERT_TRUE(generated.Ok()) << (generated.diagnostics.empty() ? generated.ast.error : generated.diagnostics.front());
	EXPECT_NE(generated.ast.source.find("0.5"), std::string::npos);
	const auto reparsed = ShaderAstBackend::Parse(generated.ast.source);
	ASSERT_TRUE(reparsed.error.empty()) << reparsed.error;
	const auto reimported = ShaderGraphTranslator::ToGraph(reparsed, ShaderType::FRAGMENT);
	ASSERT_TRUE(reimported.graph);
	EXPECT_TRUE(std::ranges::any_of(reimported.graph->nodes, [](const auto& node) {
		return node->data.kind == ShaderNodeKind::Constant && node->data.value == "0.75";
	}));

	auto legacy = nlohmann::json::parse(imported.graph->Serialize());
	legacy["schema"] = 2;
	for (auto& node : legacy["nodes"])
		for (auto& output : node["outputs"])
		{
			output["data"].erase("sourceStorage");
			output["data"].erase("sourceDeclaration");
		}
	const auto migrated = ShaderGraphData::Deserialize(legacy.dump());
	ASSERT_NE(migrated, nullptr);
	const auto* migratedSource = kind(*migrated, ShaderNodeKind::Input);
	ASSERT_NE(migratedSource, nullptr);
	EXPECT_TRUE(std::ranges::any_of(migratedSource->outputs, [](const auto& socket) {
		return socket->data.semantic == "pc.offset" && socket->data.sourceStorage == "Push Constants";
	}));
}

TEST(ShaderGraphTranslatorTest, ReassignmentUsesReachingValueAndSharedTemporary)
{
	const auto ast = ShaderAstBackend::Parse(R"(#version 450
layout(location=0) in float x; layout(location=0) out vec4 color;
void main(){float a=x*2.0;float b=a+1.0;a=b*3.0;color=vec4(a,a,a,1.0);})");
	const auto imported = ShaderGraphTranslator::ToGraph(ast, ShaderType::FRAGMENT);
	ASSERT_TRUE(imported.graph);
	ASSERT_TRUE(imported.graph->functions.front().editable) << imported.graph->functions.front().diagnostic;
	const auto* combined = kind(*imported.graph, ShaderNodeKind::Combine);
	ASSERT_NE(combined, nullptr);
	ASSERT_EQ(combined->inputs.size(), 4u);
	EXPECT_EQ(combined->inputs[0]->incoming.from, combined->inputs[1]->incoming.from);
	EXPECT_EQ(combined->inputs[1]->incoming.from, combined->inputs[2]->incoming.from);
	const auto generated = ShaderGraphTranslator::ToAST(*imported.graph);
	ASSERT_TRUE(generated.Ok()) << (generated.diagnostics.empty() ? generated.ast.error : generated.diagnostics.front());
}

TEST(ShaderGraphTranslatorTest, IfElseKeepsBranchEvaluationAndCanEditDimensions)
{
	const auto ast = ShaderAstBackend::Parse(R"(#version 450
layout(location=0) in vec4 inputColor; layout(location=0) out vec4 color;
void main(){vec3 v=inputColor.rgb;if(inputColor.a>0.5){v=normalize(v);}else{v=v*2.0;}color=vec4(v,1.0);})");
	const auto imported = ShaderGraphTranslator::ToGraph(ast, ShaderType::FRAGMENT);
	ASSERT_TRUE(imported.graph);
	ASSERT_TRUE(imported.graph->functions.front().editable) << imported.graph->functions.front().diagnostic;
	ASSERT_NE(kind(*imported.graph, ShaderNodeKind::IfElse), nullptr);
	const auto* selection = kind(*imported.graph, ShaderNodeKind::PickDimension);
	ASSERT_NE(selection, nullptr);
	std::string error;
	EXPECT_TRUE(ShaderGraphTranslator::SetParameter(*imported.graph, selection->data.id, "member", "bgr", &error)) << error;
	const auto generated = ShaderGraphTranslator::ToAST(*imported.graph);
	ASSERT_TRUE(generated.Ok()) << (generated.diagnostics.empty() ? generated.ast.error : generated.diagnostics.front());
	EXPECT_NE(generated.ast.source.find("if"), std::string::npos);
	EXPECT_NE(generated.ast.source.find("bgr"), std::string::npos);
}

TEST(ShaderGraphTranslatorTest, UnsupportedLoopsPreserveFunction)
{
	const auto ast = ShaderAstBackend::Parse(R"(#version 450
layout(location=0) out vec4 color;
void main(){float x=0.0;for(int i=0;i<3;++i){x+=1.0;}color=vec4(x);})");
	const auto imported = ShaderGraphTranslator::ToGraph(ast, ShaderType::FRAGMENT);
	ASSERT_TRUE(imported.graph);
	ASSERT_FALSE(imported.graph->functions.front().editable);
	const auto generated = ShaderGraphTranslator::ToAST(*imported.graph);
	ASSERT_TRUE(generated.Ok()) << (generated.diagnostics.empty() ? generated.ast.error : generated.diagnostics.front());
	EXPECT_EQ(generated.ast.source, ast.source);
}

TEST(ShaderGraphTranslatorTest, StructNamedRgbIsNotVectorSwizzleAndWritableMaskPreservesChannels)
{
	const auto ast = ShaderAstBackend::Parse(R"(#version 450
struct Material { vec3 rgb; float gain; };
layout(location=0) out vec4 color;
void main(){Material m=Material(vec3(0.5),2.0);vec4 v=vec4(m.rgb*m.gain,1.0);v.xy=vec2(0.2,0.3);color=v;})");
	const auto imported = ShaderGraphTranslator::ToGraph(ast, ShaderType::FRAGMENT);
	ASSERT_TRUE(imported.graph);
	ASSERT_TRUE(imported.graph->functions.front().editable) << imported.graph->functions.front().diagnostic;
	EXPECT_EQ(kind(*imported.graph, ShaderNodeKind::PickDimension), nullptr);
	EXPECT_NE(kind(*imported.graph, ShaderNodeKind::BreakStruct), nullptr);
	const auto* replace = kind(*imported.graph, ShaderNodeKind::ReplaceDimensions);
	ASSERT_NE(replace, nullptr);
	std::string error;
	EXPECT_FALSE(ShaderGraphTranslator::SetParameter(*imported.graph, replace->data.id, "member", "xx", &error));
	EXPECT_EQ(imported.graph->Find(replace->data.id)->data.member, "xy");
	const auto generated = ShaderGraphTranslator::ToAST(*imported.graph);
	ASSERT_TRUE(generated.Ok()) << (generated.diagnostics.empty() ? generated.ast.error : generated.diagnostics.front());
	EXPECT_NE(generated.ast.source.find(".xy ="), std::string::npos);
}

TEST(ShaderGraphTranslatorTest, UnusedDeclaredInputsCanFeedNewTypedComputations)
{
	const auto ast = ShaderAstBackend::Parse(R"(#version 450
layout(location=0) in float x;layout(location=1) in float unused;
layout(location=0) out float result;
void main(){result=x;})");
	const auto imported = ShaderGraphTranslator::ToGraph(ast, ShaderType::FRAGMENT);
	ASSERT_TRUE(imported.graph);
	ASSERT_TRUE(imported.graph->functions.front().editable) << imported.graph->functions.front().diagnostic;
	std::string unused, output;
	std::size_t unusedSocket = 0, resultSocket = 0;
	for (const auto& node : imported.graph->nodes)
	{
		if (node->data.kind == ShaderNodeKind::Input)
			for (std::size_t i = 0; i < node->outputs.size(); ++i)
				if (node->outputs[i]->data.semantic == "unused") { unused = node->data.id; unusedSocket = i; }
		if (node->data.kind == ShaderNodeKind::Output)
			for (std::size_t i = 0; i < node->inputs.size(); ++i)
				if (node->inputs[i]->data.semantic == "result") { output = node->data.id; resultSocket = i; }
	}
	ASSERT_FALSE(unused.empty()); ASSERT_FALSE(output.empty());
	const auto added = ShaderGraphTranslator::AddNode(*imported.graph, ShaderNodeKind::Math,
		imported.graph->functions.front().id, "clamp", "float");
	ASSERT_EQ(imported.graph->Find(added)->inputs.size(), 3u);
	ASSERT_TRUE(ShaderGraphTranslator::Connect(*imported.graph, unused, unusedSocket, added, 0));
	ASSERT_TRUE(ShaderGraphTranslator::SetParameter(*imported.graph, added, "default:input1", "0.0"));
	ASSERT_TRUE(ShaderGraphTranslator::SetParameter(*imported.graph, added, "default:input2", "1.0"));
	ASSERT_TRUE(ShaderGraphTranslator::Connect(*imported.graph, added, 0, output, resultSocket));
	const auto generated = ShaderGraphTranslator::ToAST(*imported.graph);
	ASSERT_TRUE(generated.Ok()) << (generated.diagnostics.empty() ? generated.ast.error : generated.diagnostics.front());
	EXPECT_NE(generated.ast.source.find("clamp(unused"), std::string::npos);
}

TEST(ShaderGraphTranslatorTest, ShadowingAndOutputReadAfterWriteUseDistinctDefinitions)
{
	const auto ast = ShaderAstBackend::Parse(R"(#version 450
layout(location=0) out vec4 color;
void main(){float a=2.0;{float a=10.0;a*=3.0;}color=vec4(a);color.rgb*=0.5;})");
	const auto imported = ShaderGraphTranslator::ToGraph(ast, ShaderType::FRAGMENT);
	ASSERT_TRUE(imported.graph);
	ASSERT_TRUE(imported.graph->functions.front().editable) << imported.graph->functions.front().diagnostic;
	const auto* output = kind(*imported.graph, ShaderNodeKind::Output);
	ASSERT_NE(output, nullptr);
	const auto* replace = output->inputs.front()->incoming.from->owner;
	ASSERT_EQ(replace->data.kind, ShaderNodeKind::ReplaceDimensions);
	const auto* combine = replace->inputs.front()->incoming.from->owner;
	ASSERT_EQ(combine->data.kind, ShaderNodeKind::Combine);
	EXPECT_EQ(combine->inputs.front()->incoming.from->owner->data.value, "2.0");
	for (const auto& node : imported.graph->nodes)
		if (node->data.kind == ShaderNodeKind::Input)
			for (const auto& socket : node->outputs) EXPECT_NE(socket->data.semantic, "color");
	const auto generated = ShaderGraphTranslator::ToAST(*imported.graph);
	ASSERT_TRUE(generated.Ok()) << (generated.diagnostics.empty() ? generated.ast.error : generated.diagnostics.front());
}

TEST(ShaderGraphTranslatorTest, ShortCircuitAndNestedBranchesStayConditional)
{
	const auto ast = ShaderAstBackend::Parse(R"(#version 450
layout(location=0) in float x;layout(location=0) out vec4 color;
void main(){bool valid=x>0.0&&sqrt(x)>0.5;float v=0.0;
if(valid){if(x>1.0){v=2.0;}else{v=1.0;}}else{v=-1.0;}color=vec4(v);})");
	const auto imported = ShaderGraphTranslator::ToGraph(ast, ShaderType::FRAGMENT);
	ASSERT_TRUE(imported.graph);
	ASSERT_TRUE(imported.graph->functions.front().editable) << imported.graph->functions.front().diagnostic;
	const ShaderGraphData::NodeType* squareRoot = nullptr;
	for (const auto& node : imported.graph->nodes) if (node->data.operation == "sqrt") squareRoot = node.get();
	ASSERT_NE(squareRoot, nullptr);
	EXPECT_NE(squareRoot->data.region, "root");
	const auto generated = ShaderGraphTranslator::ToAST(*imported.graph);
	ASSERT_TRUE(generated.Ok()) << (generated.diagnostics.empty() ? generated.ast.error : generated.diagnostics.front());
	EXPECT_LT(generated.ast.source.find("if"), generated.ast.source.find("sqrt("));
}

TEST(ShaderGraphTranslatorTest, ComputeWritesRetainAnExplicitOrderingDependency)
{
	const auto ast = ShaderAstBackend::Parse(R"(#version 450
layout(local_size_x=1) in;
layout(rgba32f,set=0,binding=0) uniform writeonly image2D target;
void main(){ivec2 p=ivec2(gl_GlobalInvocationID.xy);imageStore(target,p,vec4(1.0));imageStore(target,p,vec4(2.0));})");
	const auto imported = ShaderGraphTranslator::ToGraph(ast, ShaderType::COMPUTE);
	ASSERT_TRUE(imported.graph);
	ASSERT_TRUE(imported.graph->functions.front().editable) << imported.graph->functions.front().diagnostic;
	std::vector<const ShaderGraphData::NodeType*> stores;
	for (const auto& node : imported.graph->nodes) if (node->data.operation == "imageStore") stores.push_back(node.get());
	ASSERT_EQ(stores.size(), 2u);
	EXPECT_EQ(stores[0]->data.kind, ShaderNodeKind::Effect);
	EXPECT_EQ(stores[1]->data.kind, ShaderNodeKind::Effect);
	const auto* sink = kind(*imported.graph, ShaderNodeKind::Output);
	ASSERT_NE(sink, nullptr);
	EXPECT_TRUE(sink->inputs.empty());
	ASSERT_TRUE(stores[1]->inputs.back()->data.effect);
	EXPECT_EQ(stores[1]->inputs.back()->incoming.from->owner, stores[0]);
	const auto generated = ShaderGraphTranslator::ToAST(*imported.graph);
	ASSERT_TRUE(generated.Ok()) << (generated.diagnostics.empty() ? generated.ast.error : generated.diagnostics.front());
	const auto first = generated.ast.source.find("imageStore(");
	ASSERT_NE(first, std::string::npos);
	EXPECT_NE(generated.ast.source.find("imageStore(", first + 1), std::string::npos);
}

TEST(ShaderGraphTranslatorTest, ImageLoadKeepsItsPositionBeforeLaterStores)
{
	const auto ast = ShaderAstBackend::Parse(R"(#version 450
layout(local_size_x=1) in;
layout(rgba32f,set=0,binding=0) uniform image2D sourceImage;
layout(rgba32f,set=0,binding=1) uniform writeonly image2D targetImage;
void main(){
    ivec2 p=ivec2(gl_GlobalInvocationID.xy);
    vec4 oldValue=imageLoad(sourceImage,p);
    imageStore(sourceImage,p,vec4(1.0));
    imageStore(targetImage,p,oldValue);
})");
	ASSERT_TRUE(ast.error.empty()) << ast.error;
	const auto imported = ShaderGraphTranslator::ToGraph(ast, ShaderType::COMPUTE);
	ASSERT_TRUE(imported.graph);
	ASSERT_TRUE(imported.graph->functions.front().editable) << imported.graph->functions.front().diagnostic;
	const ShaderGraphData::NodeType* load = nullptr;
	const ShaderGraphData::NodeType* firstStore = nullptr;
	for (const auto& node : imported.graph->nodes)
	{
		if (node->data.operation == "imageLoad") load = node.get();
		if (node->data.operation == "imageStore" && !firstStore) firstStore = node.get();
	}
	ASSERT_NE(load, nullptr);
	ASSERT_NE(firstStore, nullptr);
	ASSERT_NE(firstStore->inputs.back()->incoming.from, nullptr);
	EXPECT_EQ(firstStore->inputs.back()->incoming.from->owner, load);
	const auto restored = imported.graph->Clone();
	ASSERT_NE(restored, nullptr);
	const auto generated = ShaderGraphTranslator::ToAST(*restored);
	ASSERT_TRUE(generated.Ok()) << (generated.diagnostics.empty() ? generated.ast.error : generated.diagnostics.front());
	EXPECT_LT(generated.ast.source.find("imageLoad("), generated.ast.source.find("imageStore("));
}

TEST(ShaderGraphTranslatorTest, TextureCoordinateConnectionRejectsIntegerVectors)
{
	const auto ast = ShaderAstBackend::Parse(R"(#version 450
layout(location=0) in ivec2 wrongCoordinate;
layout(location=0) out vec4 color;
layout(set=0,binding=0) uniform sampler2D textureSource;
void main(){color=texture(textureSource,vec2(0.0));})");
	ASSERT_TRUE(ast.error.empty()) << ast.error;
	const auto imported = ShaderGraphTranslator::ToGraph(ast, ShaderType::FRAGMENT);
	ASSERT_TRUE(imported.graph);
	const auto* source = kind(*imported.graph, ShaderNodeKind::Input);
	const auto* sample = kind(*imported.graph, ShaderNodeKind::TextureSample);
	ASSERT_NE(source, nullptr);
	ASSERT_NE(sample, nullptr);
	const auto coordinate = std::find_if(source->outputs.begin(), source->outputs.end(), [](const auto& socket) {
		return socket->data.semantic == "wrongCoordinate";
	});
	ASSERT_NE(coordinate, source->outputs.end());
	const auto sourceIndex = std::distance(source->outputs.begin(), coordinate);
	std::string error;
	EXPECT_FALSE(ShaderGraphTranslator::CanConnect(*imported.graph, source->data.id, sourceIndex,
		sample->data.id, 1, &error));
	EXPECT_FALSE(error.empty());
}

TEST(ShaderGraphTranslatorTest, HistoricalPerSymbolDocumentMigratesWithItsConnection)
{
	const auto ast = ShaderAstBackend::Parse(R"(#version 450
layout(location=0) in float x; layout(location=1) in float y;
layout(location=0) out float result;
void main(){result=y;})");
	const auto imported = ShaderGraphTranslator::ToGraph(ast, ShaderType::FRAGMENT);
	ASSERT_TRUE(imported.graph);
	ShaderGraphData historical;
	historical.stage = ShaderType::FRAGMENT;
	historical.sourceTree = ast.tree;
	historical.functions = imported.graph->functions;
	historical.declarations = imported.graph->declarations;
	historical.nextId = 4;
	for (const auto& name : {"x", "y"})
	{
		ShaderComputationNode data;
		data.id = std::string("n") + (name[0] == 'x' ? "1" : "2");
		data.function = historical.functions.front().id;
		data.region = "root"; data.kind = ShaderNodeKind::Input;
		data.operation = "Input"; data.type = "float"; data.label = name;
		data.sourcePath = name; data.properties["symbol"] = name;
		auto* node = historical.AddNode(data.id, data);
		node->AddOutput("Value")->data = {"value", "float", "value", {}, false};
	}
	ShaderComputationNode sinkData;
	sinkData.id = "n3"; sinkData.function = historical.functions.front().id;
	sinkData.region = "root"; sinkData.kind = ShaderNodeKind::Output;
	sinkData.operation = "Stage Output"; sinkData.type = "float";
	sinkData.properties["symbol"] = "result";
	auto* sink = historical.AddNode("n3", sinkData);
	sink->AddInput("result")->data = {"value", "float", "result", {}, false};
	ASSERT_TRUE(historical.Connect(historical.Find("n2")->outputs.front().get(), sink->inputs.front().get()));
	auto saved = nlohmann::json::parse(historical.Serialize());
	saved["schema"] = 1;
	const auto migrated = ShaderGraphData::Deserialize(saved.dump());
	ASSERT_NE(migrated, nullptr);
	const auto* source = kind(*migrated, ShaderNodeKind::Input);
	const auto* output = kind(*migrated, ShaderNodeKind::Output);
	ASSERT_NE(source, nullptr); ASSERT_NE(output, nullptr);
	ASSERT_EQ(source->outputs.size(), 2u);
	ASSERT_EQ(output->inputs.size(), 1u);
	EXPECT_EQ(output->inputs.front()->incoming.from->data.semantic, "y");
	const auto grouped = migrated->Serialize();
	migrated->GroupTerminals();
	EXPECT_EQ(migrated->Serialize(), grouped);
	const auto clone = migrated->Clone();
	ASSERT_NE(clone, nullptr);
	EXPECT_EQ(*migrated, *clone);
	const auto generated = ShaderGraphTranslator::ToAST(*clone);
	ASSERT_TRUE(generated.Ok()) << (generated.diagnostics.empty() ? generated.ast.error : generated.diagnostics.front());
	EXPECT_NE(generated.ast.source.find("result = y"), std::string::npos);
}

TEST(ShaderGraphTranslatorTest, RenamedFieldKeepsItsIdentityWhenOldNameIsDeclaredAgain)
{
	const auto old = ShaderAstBackend::Parse(R"(#version 450
layout(location=0) out vec4 outColor;
layout(push_constant) uniform PC { vec4 tint; } pc;
void main(){outColor=pc.tint;})");
	const auto renamed = ShaderAstBackend::Parse(R"(#version 450
layout(location=0) out vec4 outColor;
layout(push_constant) uniform PC { vec4 color; } pc;
void main(){outColor=pc.color;})");
	const auto expanded = ShaderAstBackend::Parse(R"(#version 450
layout(location=0) out vec4 outColor;
layout(push_constant) uniform PC { vec4 color; vec4 tint; } pc;
void main(){outColor=pc.color;})");
	ASSERT_TRUE(old.error.empty()) << old.error;
	ASSERT_TRUE(renamed.error.empty()) << renamed.error;
	ASSERT_TRUE(expanded.error.empty()) << expanded.error;
	auto imported = ShaderGraphTranslator::ToGraph(old, ShaderType::FRAGMENT);
	ASSERT_TRUE(imported.graph);
	ShaderGraphTranslator::UpdateInterface(*imported.graph, renamed, {}, {{"pc.tint", "pc.color"}});
	const auto* source = kind(*imported.graph, ShaderNodeKind::Input);
	ASSERT_NE(source, nullptr);
	const auto color = std::ranges::find_if(source->outputs, [](const auto& socket) {
		return socket->data.semantic == "pc.color";
	});
	ASSERT_NE(color, source->outputs.end());
	const auto originalId = (*color)->data.id;
	ShaderGraphTranslator::UpdateInterface(*imported.graph, expanded);
	source = kind(*imported.graph, ShaderNodeKind::Input);
	const auto* sink = kind(*imported.graph, ShaderNodeKind::Output);
	ASSERT_NE(source, nullptr); ASSERT_NE(sink, nullptr);
	std::set<std::string> ids;
	const ShaderGraphData::SocketOutT *colorSocket = nullptr, *tintSocket = nullptr;
	for (const auto& socket : source->outputs)
	{
		EXPECT_TRUE(ids.insert(socket->data.id).second);
		if (socket->data.semantic == "pc.color") colorSocket = socket.get();
		if (socket->data.semantic == "pc.tint") tintSocket = socket.get();
	}
	ASSERT_NE(colorSocket, nullptr); ASSERT_NE(tintSocket, nullptr);
	EXPECT_EQ(colorSocket->data.id, originalId);
	EXPECT_NE(tintSocket->data.id, originalId);
	EXPECT_EQ(colorSocket->data.sourceStorage, "Push Constants");
	EXPECT_EQ(tintSocket->data.sourceStorage, "Push Constants");
	EXPECT_EQ(colorSocket->data.sourceDeclaration, tintSocket->data.sourceDeclaration);
	ASSERT_EQ(sink->inputs.size(), 1u);
	EXPECT_EQ(sink->inputs.front()->incoming.from, colorSocket);
	const auto clone = imported.graph->Clone();
	ASSERT_NE(clone, nullptr);
	EXPECT_EQ(*imported.graph, *clone);
	const auto generated = ShaderGraphTranslator::ToAST(*clone);
	ASSERT_TRUE(generated.Ok()) << (generated.diagnostics.empty() ? generated.ast.error : generated.diagnostics.front());
	EXPECT_NE(generated.ast.source.find("pc.color"), std::string::npos);
}

TEST(ShaderGraphTranslatorTest, OutputNamedReturnDoesNotBecomeAFunctionReturn)
{
	const auto ast = ShaderAstBackend::Parse(R"(#version 450
layout(location=0) out float Return;
float helper(float x){return x*2.0;}
void main(){Return=helper(1.0);})");
	ASSERT_TRUE(ast.error.empty()) << ast.error;
	const auto imported = ShaderGraphTranslator::ToGraph(ast, ShaderType::FRAGMENT);
	ASSERT_TRUE(imported.graph);
	ASSERT_EQ(imported.graph->functions.size(), 2u);
	for (const auto& function : imported.graph->functions) ASSERT_TRUE(function.editable) << function.diagnostic;
	const auto helper = std::ranges::find_if(imported.graph->functions, [](const auto& function) {
		return function.name == "helper";
	});
	const auto main = std::ranges::find_if(imported.graph->functions, [](const auto& function) {
		return function.name == "main";
	});
	ASSERT_NE(helper, imported.graph->functions.end()); ASSERT_NE(main, imported.graph->functions.end());
	const ShaderGraphData::NodeType *helperSink = nullptr, *mainSink = nullptr;
	for (const auto& node : imported.graph->nodes)
	{
		if (node->data.kind != ShaderNodeKind::Output) continue;
		if (node->data.function == helper->id) helperSink = node.get();
		if (node->data.function == main->id) mainSink = node.get();
	}
	ASSERT_NE(helperSink, nullptr); ASSERT_NE(mainSink, nullptr);
	ASSERT_EQ(helperSink->inputs.size(), 1u);
	ASSERT_EQ(mainSink->inputs.size(), 1u);
	EXPECT_EQ(helperSink->inputs.front()->data.semantic, "return");
	EXPECT_EQ(mainSink->inputs.front()->data.semantic, "Return");
	EXPECT_NE(helperSink->inputs.front()->data.id, mainSink->inputs.front()->data.id);
	const auto clone = imported.graph->Clone();
	ASSERT_NE(clone, nullptr);
	const auto generated = ShaderGraphTranslator::ToAST(*clone);
	ASSERT_TRUE(generated.Ok()) << (generated.diagnostics.empty() ? generated.ast.error : generated.diagnostics.front());
	EXPECT_NE(generated.ast.source.find("Return ="), std::string::npos);
	EXPECT_NE(generated.ast.source.find("return "), std::string::npos);
}

TEST(ShaderGraphTranslatorTest, ForwardDefinedPureHelpersRemainEditable)
{
	const auto ast = ShaderAstBackend::Parse(R"(#version 450
layout(location=0) out float result;
float first(float x);
float second(float x);
void main(){result=first(1.0);}
float first(float x){return second(x);}
float second(float x){return x*2.0;})");
	ASSERT_TRUE(ast.error.empty()) << ast.error;
	const auto imported = ShaderGraphTranslator::ToGraph(ast, ShaderType::FRAGMENT);
	ASSERT_TRUE(imported.graph);
	ASSERT_EQ(imported.graph->functions.size(), 3u);
	EXPECT_EQ(imported.graph->functions.front().name, "main");
	for (const auto& function : imported.graph->functions) EXPECT_TRUE(function.editable) << function.diagnostic;
	const auto generated = ShaderGraphTranslator::ToAST(*imported.graph);
	ASSERT_TRUE(generated.Ok()) << (generated.diagnostics.empty() ? generated.ast.error : generated.diagnostics.front());
}

TEST(ShaderGraphTranslatorTest, OneSinkCanContainReturnRoleAndOutputNamedReturn)
{
	const auto ast = ShaderAstBackend::Parse(R"(#version 450
layout(location=0) out float Return;
float helper(float x){Return=x;return x*2.0;}
void main(){helper(1.0);})");
	ASSERT_TRUE(ast.error.empty()) << ast.error;
	const auto imported = ShaderGraphTranslator::ToGraph(ast, ShaderType::FRAGMENT);
	ASSERT_TRUE(imported.graph);
	const auto helper = std::ranges::find_if(imported.graph->functions, [](const auto& function) {
		return function.name == "helper";
	});
	ASSERT_NE(helper, imported.graph->functions.end());
	ASSERT_TRUE(helper->editable) << helper->diagnostic;
	const ShaderGraphData::NodeType* sink = nullptr;
	for (const auto& node : imported.graph->nodes)
		if (node->data.function == helper->id && node->data.kind == ShaderNodeKind::Output) sink = node.get();
	ASSERT_NE(sink, nullptr);
	ASSERT_EQ(sink->inputs.size(), 2u);
	std::set<std::string> semantics, ids;
	for (const auto& socket : sink->inputs)
	{
		semantics.insert(socket->data.semantic);
		ids.insert(socket->data.id);
	}
	EXPECT_EQ(semantics, (std::set<std::string>{"Return", "return"}));
	EXPECT_EQ(ids.size(), 2u);
	const auto generated = ShaderGraphTranslator::ToAST(*imported.graph->Clone());
	ASSERT_TRUE(generated.Ok()) << (generated.diagnostics.empty() ? generated.ast.error : generated.diagnostics.front());
	EXPECT_LT(generated.ast.source.find("Return ="), generated.ast.source.find("return "));
}

TEST(ShaderGraphTranslatorTest, ChangedMasksAndMatrixInputsReinferSocketTypes)
{
	const auto ast = ShaderAstBackend::Parse(R"(#version 450
layout(location=0) out vec4 color;void main(){color=vec4(1.0);})");
	const auto imported = ShaderGraphTranslator::ToGraph(ast, ShaderType::FRAGMENT);
	ASSERT_TRUE(imported.graph);
	const auto function = imported.graph->functions.front().id;
	const auto replacement = ShaderGraphTranslator::AddNode(*imported.graph, ShaderNodeKind::ReplaceDimensions, function, {}, "vec4");
	ASSERT_TRUE(ShaderGraphTranslator::SetParameter(*imported.graph, replacement, "member", "xyz"));
	EXPECT_EQ(imported.graph->Find(replacement)->inputs[1]->data.type, "vec3");
	const auto vector = ShaderGraphTranslator::AddNode(*imported.graph, ShaderNodeKind::Constant, function, {}, "vec4");
	const auto matrix = ShaderGraphTranslator::AddNode(*imported.graph, ShaderNodeKind::MatrixMath, function, "Multiply", "mat4");
	std::string error;
	ASSERT_TRUE(ShaderGraphTranslator::Connect(*imported.graph, vector, 0, matrix, 1, &error)) << error;
	EXPECT_EQ(imported.graph->Find(matrix)->inputs[1]->data.type, "vec4");
	EXPECT_EQ(imported.graph->Find(matrix)->outputs[0]->data.type, "vec4");
	const auto boolean = ShaderGraphTranslator::AddNode(*imported.graph, ShaderNodeKind::Constant, function, {}, "bvec3");
	EXPECT_EQ(imported.graph->Find(boolean)->data.value, "false");
}
} // namespace neurus
