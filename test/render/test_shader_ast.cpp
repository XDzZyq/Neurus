#include "shader/ShaderAstBackend.hpp"
#include "shader/ShaderGenerator.hpp"
#include "shader/RenderShader.hpp"
#include "shader/ComputeShader.hpp"
#include "shader/ShaderLibrary.hpp"
#include "shader/ShaderParser.hpp"
#include "asset/data/shader/ShaderStage.hpp"
#include "asset/data/shader/ShaderGraph.hpp"
#include "asset/data/shader/ShaderUnit.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>

namespace {

using namespace neurus;

std::string compact(std::string source)
{
	source.erase(std::remove_if(source.begin(), source.end(), [](unsigned char c) { return std::isspace(c); }),
	             source.end());
	return source;
}

const ShaderAstNode* expression(const ShaderAstDocument& document, const std::string& source)
{
	// Locate the requested syntax independently of emitter spelling (e.g. 1.0 -> 1.).
	const auto expected = ShaderAstBackend::Parse("#version 450\nvoid main() { " + source + "; }");
	const auto expression = std::ranges::find_if(expected.nodes, [](const auto& node) { return node.expression; });
	if (expression == expected.nodes.end()) return nullptr;
	const auto canonical = compact(expression->source);
	const auto found = std::ranges::find_if(document.nodes, [&](const auto& node) {
		return node.expression && compact(node.source) == canonical;
	});
	return found == document.nodes.end() ? nullptr : &*found;
}

void expectCompiles(const std::string& source, ShaderType stage)
{
	ShaderUnit unit;
	unit.code = source;
	std::string error;
	EXPECT_FALSE(ShaderLibrary::Compile(unit, stage, "ShaderAstTest", &error).empty()) << error;
}

constexpr const char* kExpressionSource = R"glsl(#version 450
layout(location = 0) out vec4 color;
void main()
{
	float a = 1.0;
	float b = 2.0;
	float c = 3.0;
	float x = a + b;
	color = vec4(x * c);
}
)glsl";

TEST(ShaderAstBackendTest, EveryShippedShaderRoundTripsAndCompiles)
{
	const std::filesystem::path root("res/shaders");
	ASSERT_TRUE(std::filesystem::is_directory(root));
	std::size_t count = 0;
	for (const auto& file : std::filesystem::recursive_directory_iterator(root))
	{
		if (!file.is_regular_file() || file.path().extension() != ".glsl")
			continue;
		SCOPED_TRACE(file.path().generic_string());
		const auto stage = ShaderTypeFromPath(file.path().string());
		ASSERT_TRUE(stage.has_value());
		std::ifstream stream(file.path());
		ASSERT_TRUE(stream.good());
		const std::string source{std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()};
		const auto document = ShaderAstBackend::Parse(source);
		ASSERT_TRUE(document.error.empty()) << document.error;
		ASSERT_FALSE(document.tree.empty());
		const auto generated = ShaderAstBackend::Generate(document);
		expectCompiles(generated, *stage);
		const auto reparsed = ShaderAstBackend::Parse(generated);
		ASSERT_TRUE(reparsed.error.empty()) << reparsed.error;
		EXPECT_EQ(ShaderAstBackend::Generate(reparsed), generated);
		++count;
	}
	EXPECT_GT(count, 0u);
}

TEST(ShaderAstBackendTest, VulkanInterfaceAndPreprocessedControlFlowSurviveAnExpressionEdit)
{
	const std::string source = R"glsl(#version 450
#define ITERATIONS 2
layout(local_size_x = 8, local_size_y = 4, local_size_z = 1) in;
layout(set = 2, binding = 3) uniform sampler2D inputImage;
layout(rgba16f, set = 2, binding = 7) uniform writeonly image2D outputImage;
layout(std430, set = 1, binding = 4) readonly buffer Weights { float weights[]; } data;
layout(push_constant) uniform Parameters { vec4 tint; } parameters;
void main()
{
	vec4 result = vec4(0.25);
	for (int i = 0; i < ITERATIONS; ++i) { result += parameters.tint * data.weights[i]; }
	if (result.a > 0.0) { result += texture(inputImage, vec2(0.5)); }
	else { result = vec4(0.0); }
	imageStore(outputImage, ivec2(gl_GlobalInvocationID.xy), result);
}
)glsl";
	const auto document = ShaderAstBackend::Parse(source);
	ASSERT_TRUE(document.error.empty()) << document.error;
	const auto* value = expression(document, "0.25");
	ASSERT_NE(value, nullptr);
	EXPECT_TRUE(std::ranges::any_of(document.nodes, [](const auto& node) { return node.kind == "if"; }));
	EXPECT_TRUE(std::ranges::any_of(document.nodes, [](const auto& node) { return node.kind == "code"; }));
	const auto generated = ShaderAstBackend::Replace(document, value->id, "0.75");
	expectCompiles(generated, ShaderType::COMPUTE);
	const auto text = compact(generated);
	EXPECT_NE(text.find("weights[]"), std::string::npos);
	EXPECT_NE(text.find("for("), std::string::npos);
	EXPECT_NE(text.find("else"), std::string::npos);
	EXPECT_NE(text.find("set=2"), std::string::npos);
	EXPECT_NE(text.find("binding=7"), std::string::npos);
	const auto metadata = ShaderParser::ParseShaderCode(generated, ShaderType::COMPUTE);
	EXPECT_EQ(metadata.local_size_x, 8u);
	EXPECT_EQ(metadata.local_size_y, 4u);
	const auto output = std::ranges::find_if(metadata.uniform_list, [](const auto& uniform) {
		return uniform.name == "outputImage";
	});
	ASSERT_NE(output, metadata.uniform_list.end());
	EXPECT_EQ(output->binding, 7);
	EXPECT_EQ(output->imageFormat, "rgba16f");
	EXPECT_EQ(output->qualifiers, "writeonly");
}

TEST(ShaderAstBackendTest, ConnectingAnOperandPreservesExpressionPrecedence)
{
	const auto document = ShaderAstBackend::Parse(kExpressionSource);
	ASSERT_TRUE(document.error.empty()) << document.error;
	const auto* source = expression(document, "a + b");
	const auto* target = expression(document, "x * c");
	ASSERT_NE(source, nullptr);
	ASSERT_NE(target, nullptr);
	ASSERT_EQ(target->inputs.size(), 2u);
	ASSERT_NE(document.graph, nullptr);
	const auto& graph = *document.graph;
	EXPECT_EQ(graph.TopologicalSort().size(), graph.nodes.size());
	const auto graphTarget = std::ranges::find_if(graph.nodes, [&](const auto& node) {
		return node->data.id == target->id;
	});
	ASSERT_NE(graphTarget, graph.nodes.end());
	ASSERT_EQ((*graphTarget)->inputs.size(), target->inputs.size());
	for (std::size_t i = 0; i < target->inputs.size(); ++i)
	{
		const auto& socket = *(*graphTarget)->inputs[i];
		ASSERT_TRUE(socket.IsConnected());
		EXPECT_EQ(socket.owner, graphTarget->get());
		EXPECT_EQ(socket.incoming.to, &socket);
		EXPECT_EQ(socket.incoming.from->owner->data.id, target->inputs[i].node);
		EXPECT_EQ(socket.data.operand, i);
	}
	const auto connected = ShaderAstBackend::Connect(document, source->id, target->id, 0);
	std::string expected = kExpressionSource;
	expected.replace(expected.find("x * c"), std::string("x * c").size(), "(a + b) * c");
	const auto expectedDocument = ShaderAstBackend::Parse(expected);
	ASSERT_TRUE(expectedDocument.error.empty()) << expectedDocument.error;
	EXPECT_EQ(connected, ShaderAstBackend::Generate(expectedDocument));
	expectCompiles(connected, ShaderType::FRAGMENT);
	EXPECT_EQ(ShaderAstBackend::Generate(document), ShaderAstBackend::Generate(ShaderAstBackend::Parse(kExpressionSource)));
}

TEST(ShaderAstBackendTest, RejectsCyclicCrossFunctionAndSideEffectConnections)
{
	const auto document = ShaderAstBackend::Parse(R"glsl(#version 450
layout(location = 0) out vec4 color;
float sideEffect(inout float value) { value += 1.0; return value; }
float helper(float value) { return value * 2.0; }
void main()
{
	float x = 1.0;
	float y = sideEffect(x);
	color = vec4((x + y) * 3.0);
}
)glsl");
	ASSERT_TRUE(document.error.empty()) << document.error;
	const auto* ancestor = expression(document, "(x + y) * 3.0");
	const auto* child = expression(document, "x + y");
	const auto* otherFunction = expression(document, "value * 2.0");
	const auto* call = expression(document, "sideEffect(x)");
	ASSERT_NE(ancestor, nullptr);
	ASSERT_NE(child, nullptr);
	ASSERT_NE(otherFunction, nullptr);
	ASSERT_NE(call, nullptr);
	EXPECT_THROW(ShaderAstBackend::Connect(document, ancestor->id, child->id, 0), std::invalid_argument);
	EXPECT_THROW(ShaderAstBackend::Connect(document, otherFunction->id, child->id, 0), std::invalid_argument);
	EXPECT_THROW(ShaderAstBackend::Connect(document, call->id, child->id, 0), std::invalid_argument);
	EXPECT_THROW(ShaderAstBackend::Connect(document, child->id, ancestor->id, 100), std::invalid_argument);
}

TEST(ShaderAstBackendTest, StructureInsertionAndRemovalPreserveTheOtherDeclarations)
{
	const auto document = ShaderAstBackend::Parse(kExpressionSource);
	ASSERT_TRUE(document.error.empty()) << document.error;
	const auto withFunction = ShaderAstBackend::Append(document, "", "float extra(float v) { return v + 1.0; }");
	const auto updated = ShaderAstBackend::Parse(withFunction);
	ASSERT_TRUE(updated.error.empty()) << updated.error;
	const auto function = std::ranges::find_if(updated.nodes, [](const auto& node) {
		return node.kind == "function" && node.source.find("extra") != std::string::npos;
	});
	ASSERT_NE(function, updated.nodes.end());
	expectCompiles(withFunction, ShaderType::FRAGMENT);
	EXPECT_EQ(ShaderAstBackend::Remove(updated, function->id), ShaderAstBackend::Generate(document));
}


TEST(ShaderAstBackendTest, StructureEditsPreserveDirectivesAndCustomFunctionTypes)
{
	const auto document = ShaderAstBackend::Parse(kExpressionSource);
	ASSERT_TRUE(document.error.empty()) << document.error;
	const auto version = std::ranges::find_if(document.nodes, [](const auto& node) {
		return node.source.starts_with("#version");
	});
	ASSERT_NE(version, document.nodes.end());
	const auto changed = ShaderAstBackend::Replace(document, version->id, "#version 460\n");
	EXPECT_NE(changed.find("#version 460"), std::string::npos);
	const auto appended = ShaderAstBackend::Append(document, "", "#extension GL_EXT_multiview : enable\n");
	EXPECT_NE(appended.find("#extension GL_EXT_multiview : enable"), std::string::npos);

	auto structure = ShaderParser::ParseShaderCode(R"glsl(#version 450
struct Payload { vec4 color; };
const ivec2 offsets = ivec2(1, 2);
Payload makePayload() { return Payload(vec4(offsets, 0, 1)); }
void touch(inout Payload value) { value.color *= 0.5; }
layout(location = 0) out vec4 color;
void main() { Payload value = makePayload(); touch(value); color = value.color; }
)glsl", ShaderType::FRAGMENT);
	ASSERT_TRUE(structure.ast.error.empty()) << structure.ast.error;
	ASSERT_EQ(structure.pass_list.size(), 1u);
	structure.pass_list.front().location = 1;
	const auto generated = ShaderGenerator::Generate(structure);
	const auto normalized = compact(generated);
	EXPECT_NE(normalized.find("location=1"), std::string::npos);
	EXPECT_NE(normalized.find("voidtouch(inoutPayloadvalue)"), std::string::npos);
	EXPECT_NE(normalized.find("PayloadmakePayload()"), std::string::npos);
	EXPECT_NE(normalized.find("constivec2offsets"), std::string::npos);
	expectCompiles(generated, ShaderType::FRAGMENT);
}


TEST(ShaderAstBackendTest, ParserRejectionPreservesWorkingMetadataAndBytecode)
{
	ShaderUnit draft;
	draft.code = kExpressionSource;
	ShaderLibrary::CompileEditedUnit(draft, ShaderType::FRAGMENT, "Supported", false);
	ASSERT_FALSE(draft.spv.empty());
	ASSERT_EQ(draft.parsed.pass_list.size(), 1u);
	const auto workingSpv = draft.spv;
	const auto workingPorts = draft.parsed.pass_list;
	draft.code.insert(draft.code.find('\n') + 1, "#extension GL_EXT_debug_printf : enable\n");
	draft.code.replace(draft.code.find("location = 0"), std::string("location = 0").size(), "location = 1");
	const auto source = draft.code;
	const auto unsupported = ShaderParser::ParseShaderCode(source, ShaderType::FRAGMENT);
	ASSERT_FALSE(unsupported.ast.error.empty());
	draft.parsed.ast = unsupported.ast;

	// The compiler accepts this extension, but publication cannot use stale port metadata.
	std::string error;
	ASSERT_FALSE(ShaderLibrary::Compile(draft, ShaderType::FRAGMENT, "CompilerSupported", &error).empty()) << error;
	EXPECT_THROW(ShaderLibrary::CompileEditedUnit(draft, ShaderType::FRAGMENT, "UnsupportedAst", false),
	             std::invalid_argument);
	EXPECT_EQ(draft.code, source);
	EXPECT_EQ(draft.parsed.pass_list, workingPorts);
	EXPECT_EQ(draft.spv, workingSpv);
	EXPECT_THROW(ShaderGenerator::Generate(draft.parsed), std::invalid_argument);

	ShaderUnit vertex;
	vertex.code = "#version 450\nvoid main() { gl_Position = vec4(0.0); }\n";
	ShaderLibrary::CompileEditedUnit(vertex, ShaderType::VERTEX, "WorkingVertex", false);
	const auto vertexSpv = vertex.spv;
	draft.spv.clear();
	draft.parsed.ast = {}; // Simulate the derived cache being absent after deserialization.
	RenderShader restored("Restored", vertex, draft);
	EXPECT_FALSE(restored.CompileToSpv(&error));
	EXPECT_FALSE(error.empty());
	EXPECT_EQ(restored.GetVertex().spv, vertexSpv);
	EXPECT_TRUE(restored.GetFragment().spv.empty());
	EXPECT_EQ(restored.GetFragment().parsed.pass_list, workingPorts);

	ComputeShader compute("RestoredCompute");
	auto& unit = compute.GetStage(ShaderType::COMPUTE);
	unit.code = "#version 450\n#extension GL_EXT_debug_printf : enable\n"
	            "layout(local_size_x = 1) in;\nvoid main() {}\n";
	unit.parsed.SetLocalSize(1, 1, 1);
	EXPECT_FALSE(compute.CompileToSpv());
	EXPECT_FALSE(unit.compileError.empty());
	EXPECT_TRUE(unit.spv.empty());
	EXPECT_EQ(unit.parsed.local_size_x, 1u);
}

TEST(ShaderAstBackendTest, InvalidSyntaxHasDiagnosticsAndCannotBeGenerated)
{
	const auto invalid = ShaderAstBackend::Parse("#version 450\nvoid main() { float value = ; }");
	EXPECT_FALSE(invalid.error.empty());
	EXPECT_TRUE(invalid.tree.empty());
	EXPECT_THROW(ShaderAstBackend::Generate(invalid), std::invalid_argument);
	const auto valid = ShaderAstBackend::Parse(kExpressionSource);
	ASSERT_TRUE(valid.error.empty()) << valid.error;
	EXPECT_THROW(ShaderAstBackend::Replace(valid, "/missing/node", "1.0"), std::invalid_argument);
	const auto* value = expression(valid, "1.0");
	ASSERT_NE(value, nullptr);
	EXPECT_THROW(ShaderAstBackend::Replace(valid, value->id, ") invalid ("), std::invalid_argument);
}

} // namespace
