#include "shader/ShaderAstBackend.hpp"
#include "shader/ShaderGraphTranslator.hpp"
#include "shader/ShaderLibrary.hpp"
#include "shader/ShaderParser.hpp"
#include "asset/data/shader/ShaderUnit.hpp"

#include <gtest/gtest.h>
#include <filesystem>
#include <fstream>
#include <iterator>

namespace {
TEST(ShaderGraphTranslatorTest, ShippedShaderGraphsGenerateCompilableCodeWithUnchangedInterfaces)
{
	using namespace neurus;
	std::size_t shaders = 0, editableFunctions = 0;
	for (const auto& file : std::filesystem::recursive_directory_iterator("res/shaders"))
	{
		if (!file.is_regular_file() || file.path().extension() != ".glsl") continue;
		SCOPED_TRACE(file.path().generic_string());
		const auto stage = ShaderTypeFromPath(file.path().string());
		ASSERT_TRUE(stage.has_value());
		std::ifstream stream(file.path());
		const std::string source{std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()};
		const auto parsed = ShaderParser::ParseShaderCode(source, *stage);
		ASSERT_TRUE(parsed.ast.error.empty()) << parsed.ast.error;
		const auto translated = ShaderGraphTranslator::ToGraph(parsed.ast, *stage);
		ASSERT_TRUE(translated.graph) << (translated.diagnostics.empty() ? "No graph" : translated.diagnostics.front());
		for (const auto& function : translated.graph->functions)
		{
			if (function.editable) ++editableFunctions;
			if (file.path().filename() == "gbuffer.vert.glsl" && function.name == "main")
				EXPECT_TRUE(function.editable) << function.diagnostic;
		}
		const auto lowered = ShaderGraphTranslator::ToAST(*translated.graph);
		ASSERT_TRUE(lowered.Ok()) << (lowered.diagnostics.empty() ? lowered.ast.error : lowered.diagnostics.front());
		ShaderUnit unit;
		unit.code = ShaderAstBackend::Generate(lowered.ast);
		std::string error;
		EXPECT_FALSE(ShaderLibrary::Compile(unit, *stage, "SemanticGraphCorpus", &error).empty()) << error;
		const auto after = ShaderParser::ParseShaderCode(unit.code, *stage);
		EXPECT_EQ(parsed.AB_list, after.AB_list);
		EXPECT_EQ(parsed.pass_list, after.pass_list);
		EXPECT_EQ(parsed.uniform_list, after.uniform_list);
		EXPECT_EQ(parsed.SB_list, after.SB_list);
		EXPECT_EQ(parsed.ubuffer_list, after.ubuffer_list);
		EXPECT_EQ(parsed.push_constants, after.push_constants);
		EXPECT_EQ(parsed.local_size_x, after.local_size_x);
		EXPECT_EQ(parsed.local_size_y, after.local_size_y);
		EXPECT_EQ(parsed.local_size_z, after.local_size_z);
		++shaders;
	}
	EXPECT_GT(shaders, 0u);
	EXPECT_GT(editableFunctions, 0u);
}
}
