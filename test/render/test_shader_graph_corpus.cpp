#include "shader/ShaderAstBackend.hpp"
#include "shader/ShaderGraphTranslator.hpp"
#include "shader/ShaderLibrary.hpp"
#include "shader/ShaderParser.hpp"
#include "asset/data/shader/ShaderUnit.hpp"

#include <gtest/gtest.h>
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string_view>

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
		if (file.path().filename() == "pbr_lighting.comp.glsl")
		{
			for (const auto& name : {"main", "evaluateLTC", "PointLightContribution",
				"SunLightContribution", "SpotLightContribution", "AreaLightContribution", "IBLContribution"})
			{
				const auto function = std::ranges::find_if(translated.graph->functions, [&](const auto& entry) {
					return entry.name == name;
				});
				ASSERT_NE(function, translated.graph->functions.end()) << name;
				ASSERT_TRUE(function->editable) << name << ": " << function->diagnostic;
				const auto loopCount = std::ranges::count_if(translated.graph->loops, [&](const auto& loop) {
					return loop.function == function->id;
				});
				if (std::string_view(name) == "main" || std::string_view(name) == "IBLContribution")
					EXPECT_EQ(loopCount, 0) << name;
				else EXPECT_GE(loopCount, std::string_view(name) == "evaluateLTC" ? 2 : 1) << name;
				for (const auto& loop : translated.graph->loops)
				{
					if (loop.function != function->id) continue;
					const auto* begin = translated.graph->Find(loop.beginNode);
					const auto* end = translated.graph->Find(loop.endNode);
					ASSERT_NE(begin, nullptr) << name;
					ASSERT_NE(end, nullptr) << name;
					EXPECT_EQ(begin->data.kind, ShaderNodeKind::LoopBegin);
					EXPECT_EQ(end->data.kind, ShaderNodeKind::LoopEnd);
					EXPECT_FALSE(loop.carried.empty()) << name;
				}
				if (loopCount > 0)
					EXPECT_TRUE(std::ranges::any_of(translated.graph->nodes, [&](const auto& node) {
						return node->data.function == function->id && node->data.kind == ShaderNodeKind::Math;
					})) << name;
			}
			const auto hasNode = [&](const std::string& functionName, ShaderNodeKind kind) {
				const auto function = std::ranges::find_if(translated.graph->functions, [&](const auto& entry) {
					return entry.name == functionName;
				});
				return std::ranges::any_of(translated.graph->nodes, [&](const auto& node) {
					return node->data.function == function->id && node->data.kind == kind;
				});
			};
			EXPECT_TRUE(hasNode("evaluateLTC", ShaderNodeKind::ArrayConstruct));
			EXPECT_TRUE(hasNode("evaluateLTC", ShaderNodeKind::ArrayRead));
			EXPECT_TRUE(hasNode("evaluateLTC", ShaderNodeKind::ArrayUpdate));
			EXPECT_TRUE(hasNode("PointLightContribution", ShaderNodeKind::BufferRead));
			EXPECT_TRUE(hasNode("PointLightContribution", ShaderNodeKind::LoopContinue));
			const auto main = std::ranges::find_if(translated.graph->functions, [](const auto& function) {
				return function.name == "main";
			});
			for (const auto& name : {"PointLightContribution", "SunLightContribution",
				"SpotLightContribution", "AreaLightContribution", "IBLContribution"})
				EXPECT_EQ(std::ranges::count_if(translated.graph->nodes, [&](const auto& node) {
					return node->data.function == main->id
						&& node->data.kind == ShaderNodeKind::FunctionCall
						&& node->data.operation == name;
				}), 1) << name;
			const auto area = std::ranges::find_if(translated.graph->functions, [](const auto& function) {
				return function.name == "AreaLightContribution";
			});
			EXPECT_EQ(std::ranges::count_if(translated.graph->nodes, [&](const auto& node) {
				return node->data.function == area->id && node->data.kind == ShaderNodeKind::FunctionCall
					&& node->data.operation == "evaluateLTC";
			}), 2);
		}
		const auto lowered = ShaderGraphTranslator::ToAST(*translated.graph);
		ASSERT_TRUE(lowered.Ok()) << (lowered.diagnostics.empty() ? lowered.ast.error : lowered.diagnostics.front());
		ShaderUnit unit;
		unit.code = ShaderAstBackend::Generate(lowered.ast);
		if (file.path().filename() == "pbr_lighting.comp.glsl")
		{
			EXPECT_NE(unit.code.find("for ("), std::string::npos);
			EXPECT_NE(unit.code.find("continue;"), std::string::npos);
			EXPECT_NE(unit.code.find("lights["), std::string::npos);
			EXPECT_NE(unit.code.find("corners["), std::string::npos);
		}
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
