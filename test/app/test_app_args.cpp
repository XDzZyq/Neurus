/**
 * @file test_app_args.cpp
 * @brief Parsing tests for the application command-line flags.
 */

#include <gtest/gtest.h>

#include "app/AppArgs.hpp"
#include "app/ApplicationCore.hpp"
#include "command/Commands.hpp"
#include "editor/Editor.hpp"
#include "plugin/PluginManager.hpp"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>
#include <string>
#include <vector>

using namespace neurus;

TEST(AppArgs, UnrecognizedFlagsLeaveDefaultsInPlace)
{
	char arg0[] = "Neurus";
	char arg1[] = "--some-qt-flag";
	char arg2[] = "value";
	char* argv[] = {arg0, arg1, arg2};

	const auto args = AppArgs::Parse(3, argv);
	EXPECT_TRUE(args.error.empty());
	EXPECT_FALSE(args.session.has_value());
	EXPECT_FALSE(args.project.has_value());
	EXPECT_EQ(args.width, 1280u);
	EXPECT_EQ(args.height, 720u);
}

TEST(AppArgs, ParsesSeparateAndJoinedFlagValues)
{
	const std::vector<std::string> forms[] = {
		{"Neurus", "--session", "build-1", "--project", "C:/work/p.neurus.json", "--width", "1920", "--height=1080"},
		{"Neurus", "--session=build-1", "--project=C:/work/p.neurus.json", "--width=1920", "--height", "1080"}
	};
	for (const auto& arguments : forms)
	{
		SCOPED_TRACE(arguments[1]);
		const auto args = AppArgs::Parse(arguments);
		EXPECT_TRUE(args.error.empty());
		EXPECT_EQ(args.width, 1920u);
		EXPECT_EQ(args.height, 1080u);
		EXPECT_EQ(args.session, "build-1");
		EXPECT_EQ(args.project, "C:/work/p.neurus.json");
	}
}

TEST(AppArgs, ParsesRepeatedAndCommaSeparatedPreloads)
{
	const std::vector<std::string> arguments{
		"Neurus", "--preload", "json", "--preload=numpy,torch", "--preload=scipy"};

	const auto args = AppArgs::Parse(arguments);
	EXPECT_TRUE(args.error.empty());
	ASSERT_EQ(args.preload.size(), 4u);
	EXPECT_EQ(args.preload[0], "json");
	EXPECT_EQ(args.preload[1], "numpy");
	EXPECT_EQ(args.preload[2], "torch");
	EXPECT_EQ(args.preload[3], "scipy");
}

TEST(AppArgs, PreloadWithoutAValueIsAnError)
{
	const std::vector<std::string> arguments{"Neurus", "--preload"};

	const auto args = AppArgs::Parse(arguments);
	EXPECT_FALSE(args.error.empty());
	EXPECT_TRUE(args.preload.empty());
}

TEST(AppArgs, RejectsMalformedExtents)
{
	// A numeric prefix, a negative value, zero, an out-of-range value and an
	// empty token must all be rejected: std::stoul accepted the first, wrapped
	// the second, and the renderer would have used the result as its extent.
	for (const char* bad : {"1280px", "-1", "0", "99999", ""})
	{
		const std::vector<std::string> arguments{"Neurus", "--width", bad};
		const auto args = AppArgs::Parse(arguments);
		EXPECT_FALSE(args.error.empty()) << "accepted --width '" << bad << "'";
		EXPECT_EQ(args.width, 1280u) << "a rejected token must not change the value";
	}
}

TEST(PluginDiscovery, ListsQualifiedTypedExportsAlongsideScriptAndCommandContributions)
{
	namespace fs = std::filesystem;
	using Json = nlohmann::json;
	const auto root = fs::temp_directory_path() /
		("neurus-plugin-discovery-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
	struct Cleanup { fs::path root; ~Cleanup() { std::error_code ignored; fs::remove_all(root, ignored); } } cleanup{root};
	const auto store = root / "store";
	const auto package = store / "test_tools" / "versions" / "1.0" / std::string(64, 'a');
	fs::create_directories(package / "assets");
	const Json manifest = {
		{"name", "test-tools"}, {"namespace", "test_tools"}, {"version", "1.0"},
		{"display_name", "Test Tools"}, {"python_root", "res/python"},
		{"manifest_digest", std::string(64, 'a')}, {"dependencies", Json::array()},
		{"contributions", Json::array({
			{{"kind", "script"}, {"id", "launch"}, {"entry", "tools:launch"}},
			{{"kind", "command"}, {"id", "inspect"}, {"entry", "tools:inspect"}}})},
		{"libraries", Json::array({{{"source", "assets/library.neurus.json"}}})},
		{"exports", Json::array({
			{{"id", "test_tools:filter"}, {"uid", 1}, {"type", "neurus::RenderGraphNodeData"}, {"source", "assets/library.neurus.json"}},
			{{"id", "test_tools:scene"}, {"uid", 2}, {"type", "neurus::RenderGraphData"}, {"source", "assets/library.neurus.json"}},
			{{"id", "test_tools:shader"}, {"uid", 3}, {"type", "neurus::ComputeShader"}, {"source", "assets/library.neurus.json"}}})}
	};
	std::ofstream(package / "manifest.json") << manifest.dump();
	std::ofstream(package / "assets/library.neurus.json") << Json{
		{"project", {
			{"m_resources", {{"next_uid", 4}, {"resources_", Json::array({
				{{"key", 1}, {"type", "neurus::RenderGraphNodeData"}, {"data", Json::object()}},
				{{"key", 2}, {"type", "neurus::RenderGraphData"}, {"data", Json::object()}},
				{{"key", 3}, {"type", "neurus::ComputeShader"}, {"data", Json::object()}}})}}},
			{"proj_exports", {{"exports", Json::array({
				{{"id", "filter"}, {"uid", 1}, {"type", "neurus::RenderGraphNodeData"}},
				{{"id", "scene"}, {"uid", 2}, {"type", "neurus::RenderGraphData"}},
				{{"id", "shader"}, {"uid", 3}, {"type", "neurus::ComputeShader"}}})}}}
		}}
	}.dump();
	fs::create_directories(store);
	std::ofstream(store / "registry.json") << Json{
		{"schema_version", 1}, {"generation", 7},
		{"plugins", {{"test_tools", {{"manifest", manifest}, {"generation", 7}, {"enabled", true}}}}}
	}.dump();
	ApplicationCore core;
	core.InitializePlugins(plugin::PluginPaths{store, {}, {}, root / "environment", {}});
	Editor editor(nullptr, core.RenderDefaults());
	const auto list = core.ExecutePluginCommand({command::kPluginList, Json::object()}, editor);
	ASSERT_TRUE(list.ok) << list.message;
	ASSERT_EQ(list.details.at("plugins").size(), 1u);
	const auto& listed = list.details.at("plugins").at(0);
	EXPECT_EQ(listed.at("contributions").size(), 2u);
	EXPECT_EQ(listed.at("contributions").at(0).at("kind"), "script");
	EXPECT_EQ(listed.at("contributions").at(1).at("kind"), "command");
	ASSERT_EQ(listed.at("exports").size(), 3u);
	EXPECT_EQ(listed.at("exports").at(0), Json({{"id", "test_tools:filter"}, {"uid", 1},
		{"type", "neurus::RenderGraphNodeData"}, {"source", "assets/library.neurus.json"}}));
	EXPECT_EQ(listed.at("exports").at(1).at("type"), "neurus::RenderGraphData");
	EXPECT_EQ(listed.at("exports").at(2).at("type"), "neurus::ComputeShader");
	const auto info = core.ExecutePluginCommand({command::kPluginInfo, {{"namespace", "test_tools"}}}, editor);
	ASSERT_TRUE(info.ok) << info.message;
	EXPECT_EQ(info.details.at("exports"), listed.at("exports"));
	EXPECT_EQ(info.details.at("contributions"), listed.at("contributions"));
}
