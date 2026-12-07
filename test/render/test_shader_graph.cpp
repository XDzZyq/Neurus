#include "shader/ShaderAstBackend.hpp"
#include "shader/ShaderGraphTranslator.hpp"

#include <gtest/gtest.h>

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
		if (node->data.kind == ShaderNodeKind::Input && node->data.properties.at("symbol") == "pc")
		{
			++blocks;
			EXPECT_EQ(node->outputs.size(), 3u);
		}
		if (node->data.kind == ShaderNodeKind::PickDimension) ++selections;
		if (node->data.kind == ShaderNodeKind::Output)
		{
			EXPECT_TRUE(node->outputs.empty());
			ASSERT_EQ(node->inputs.size(), 1u);
			EXPECT_NE(node->inputs.front()->incoming.from, nullptr);
		}
	}
	EXPECT_EQ(blocks, 1);
	EXPECT_EQ(selections, 2);
	const auto generated = ShaderGraphTranslator::ToAST(*translated.graph);
	ASSERT_TRUE(generated.Ok()) << (generated.diagnostics.empty() ? generated.ast.error : generated.diagnostics.front());
	EXPECT_NE(generated.ast.source.find("gl_Position"), std::string::npos);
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
	for (const auto& node : imported.graph->nodes)
	{
		if (node->data.kind == ShaderNodeKind::Input && node->data.properties.at("symbol") == "unused") unused = node->data.id;
		if (node->data.kind == ShaderNodeKind::Output) output = node->data.id;
	}
	ASSERT_FALSE(unused.empty()); ASSERT_FALSE(output.empty());
	const auto added = ShaderGraphTranslator::AddNode(*imported.graph, ShaderNodeKind::Math,
		imported.graph->functions.front().id, "clamp", "float");
	ASSERT_EQ(imported.graph->Find(added)->inputs.size(), 3u);
	ASSERT_TRUE(ShaderGraphTranslator::Connect(*imported.graph, unused, 0, added, 0));
	ASSERT_TRUE(ShaderGraphTranslator::SetParameter(*imported.graph, added, "default:input1", "0.0"));
	ASSERT_TRUE(ShaderGraphTranslator::SetParameter(*imported.graph, added, "default:input2", "1.0"));
	ASSERT_TRUE(ShaderGraphTranslator::Connect(*imported.graph, added, 0, output, 0));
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
		if (node->data.kind == ShaderNodeKind::Input) EXPECT_NE(node->data.properties.at("symbol"), "color");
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
	ASSERT_TRUE(stores[1]->inputs.back()->data.effect);
	EXPECT_EQ(stores[1]->inputs.back()->incoming.from->owner, stores[0]);
	const auto generated = ShaderGraphTranslator::ToAST(*imported.graph);
	ASSERT_TRUE(generated.Ok()) << (generated.diagnostics.empty() ? generated.ast.error : generated.diagnostics.front());
	const auto first = generated.ast.source.find("imageStore(");
	ASSERT_NE(first, std::string::npos);
	EXPECT_NE(generated.ast.source.find("imageStore(", first + 1), std::string::npos);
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
