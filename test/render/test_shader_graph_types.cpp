#include "shader/ShaderGraphTranslationInternal.hpp"
#include "shader/ShaderAstBackend.hpp"

#include <gtest/gtest.h>
#include <stdexcept>

namespace {
using namespace neurus;
using namespace neurus::shader_graph;

TEST(ShaderGraphTypesTest, ScalarVectorMatrixAndResourceNamesUseActualParserEnums)
{
	const auto ast = ShaderAstBackend::Parse("#version 450\n"
		"uint u; ivec3 i; dvec2 d; mat2x3 m; dmat4x2 dm; uniform usampler2D tex; void main() {}\n");
	ASSERT_TRUE(ast.error.empty()) << ast.error;
	const auto tree = Json::parse(ast.tree);
	const std::vector<std::string> expected{"uint", "ivec3", "dvec2", "mat2x3", "dmat4x2", "usampler2D"};
	std::size_t i = 0;
	for (const auto& item : tree)
	{
		if (!content(item).contains("Declaration")) continue;
		ASSERT_LT(i, expected.size());
		const auto& declaration = content(content(item).at("Declaration"));
		const auto& head = content(content(declaration.at("InitDeclaratorList")).at("head"));
		EXPECT_EQ(typeName(head.at("ty")), expected[i]);
		EXPECT_EQ(typeName(typeSpecifier(expected[i])), expected[i]);
		++i;
	}
	EXPECT_EQ(i, expected.size());
}

TEST(ShaderGraphTypesTest, CompositeConstantsBuildTypedConstructorAstWithoutParsingSourceText)
{
	const auto vector = literal("vec3", "1, 0.5, -2");
	EXPECT_EQ(content(vector).at("FunCall").at(1).size(), 3u);
	EXPECT_EQ(content(literal("mat2x3", "1")).at("FunCall").at(1).size(), 1u);
	EXPECT_EQ(content(literal("dmat2", "1, 2, 3, 4")).at("FunCall").at(1).size(), 4u);
	EXPECT_NO_THROW(literal("bvec2", "true, false"));
	EXPECT_THROW(literal("vec3", "1,2"), std::invalid_argument);
	EXPECT_THROW(literal("vec2", "1,"), std::invalid_argument);
	EXPECT_THROW(literal("ivec2", "1.5,2"), std::invalid_argument);
	EXPECT_THROW(literal("vec2", "foo(),2"), std::invalid_argument);
	EXPECT_THROW(literal("mat2", "1,2,3"), std::invalid_argument);
}

TEST(ShaderGraphTypesTest, MatrixMultiplicationUsesRowsAndColumnsAndRejectsWrongShapes)
{
	EXPECT_EQ(binaryType("Multiply", "mat2x3", "vec2"), "vec3");
	EXPECT_EQ(binaryType("Multiply", "vec3", "mat2x3"), "vec2");
	EXPECT_EQ(binaryType("Multiply", "mat2x3", "mat4x2"), "mat4x3");
	EXPECT_EQ(callType("transpose", {"dmat2x3"}), "dmat3x2");
	EXPECT_THROW(binaryType("Multiply", "mat2x3", "vec3"), std::invalid_argument);
	EXPECT_THROW(binaryType("Multiply", "mat2x3", "mat3"), std::invalid_argument);
	EXPECT_THROW(callType("inverse", {"mat2x3"}), std::invalid_argument);
	EXPECT_THROW(binaryType("Add", "vec2", "vec3"), std::invalid_argument);
	EXPECT_THROW(binaryType("Modulo", "float", "float"), std::invalid_argument);
	EXPECT_EQ(binaryEnum("Less"), "Lt");
	EXPECT_EQ(binaryType("Less", "float", "int"), "bool");
}

TEST(ShaderGraphTypesTest, SwizzlesPreserveChannelsAndRestrictWritableMasks)
{
	EXPECT_EQ(swizzleType("vec4", "bgra"), "vec4");
	EXPECT_EQ(swizzleType("ivec3", "rrr"), "ivec3");
	EXPECT_EQ(swizzleType("vec4", "s"), "float");
	EXPECT_EQ(swizzleType("dvec2", "yx", true), "dvec2");
	EXPECT_THROW(swizzleType("vec2", "xyz"), std::invalid_argument);
	EXPECT_THROW(swizzleType("vec4", "xr"), std::invalid_argument);
	EXPECT_THROW(swizzleType("vec4", "rr", true), std::invalid_argument);
	EXPECT_THROW(swizzleType("Color", "rgb"), std::invalid_argument);
}

TEST(ShaderGraphTypesTest, BuiltinSignaturesDeriveResultsAndRejectInvalidArity)
{
	EXPECT_EQ(callType("step", {"float", "vec3"}), "vec3");
	EXPECT_EQ(callType("smoothstep", {"float", "float", "vec4"}), "vec4");
	EXPECT_EQ(callType("dot", {"dvec3", "dvec3"}), "double");
	EXPECT_EQ(callType("texture", {"sampler2DShadow", "vec3"}), "float");
	EXPECT_EQ(callType("imageLoad", {"image2D", "ivec2"}), "vec4");
	EXPECT_EQ(callType("textureSize", {"sampler3D", "int"}), "ivec3");
	EXPECT_EQ(callType("imageSize", {"image1D"}), "int");
	EXPECT_EQ(callType("imageSize", {"imageCubeArray"}), "ivec3");
	EXPECT_EQ(callType("packDouble2x32", {"uvec2"}), "double");
	EXPECT_THROW(callType("normalize", {"vec3", "vec3"}), std::invalid_argument);
	EXPECT_THROW(callType("normalize", {"float"}), std::invalid_argument);
	EXPECT_THROW(callType("dot", {"float", "float"}), std::invalid_argument);
	EXPECT_THROW(callType("texture", {"sampler2D", "ivec2"}), std::invalid_argument);
	EXPECT_THROW(callType("texture", {"samplerCube", "vec2"}), std::invalid_argument);
	EXPECT_THROW(callType("texelFetch", {"sampler2D", "vec2", "int"}), std::invalid_argument);
	EXPECT_THROW(callType("imageLoad", {"image2D", "vec2"}), std::invalid_argument);
	EXPECT_THROW(callType("cross", {"vec2", "vec2"}), std::invalid_argument);
	EXPECT_THROW(callType("mix", {"vec3", "vec4", "float"}), std::invalid_argument);
	EXPECT_THROW(callType("vec3", {"float", "float"}), std::invalid_argument);
	EXPECT_THROW(literal("float", "3.5e38"), std::invalid_argument);
	EXPECT_THROW(literal("uint", "-1"), std::invalid_argument);
}
}
