#include <gtest/gtest.h>

#include "cli/CliMain.hpp"
#include "platform/PlatformProcess.hpp"

#include <nlohmann/json.hpp>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace {

namespace fs = std::filesystem;
using Json = nlohmann::json;

struct OfflinePlugin
{
	fs::path root;
	std::string previousRoot;

	OfflinePlugin()
	{
		previousRoot = neurus::EnvironmentValue("NEURUS_PLUGIN_ROOT");
		root = fs::temp_directory_path() /
			("neurus-cli-exports-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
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
				{{"id", "test_tools:filter"}, {"uid", 1}, {"type", "neurus::RenderGraphNodeData"},
				 {"source", "assets/library.neurus.json"}},
				{{"id", "test_tools:scene"}, {"uid", 2}, {"type", "neurus::RenderGraphData"},
				 {"source", "assets/library.neurus.json"}}})}
		};
		std::ofstream(package / "manifest.json") << manifest.dump();
		std::ofstream(package / "assets/library.neurus.json") << Json{
			{"project", {
				{"m_resources", {{"next_uid", 3}, {"resources_", Json::array({
					{{"key", 1}, {"type", "neurus::RenderGraphNodeData"}, {"data", Json::object()}},
					{{"key", 2}, {"type", "neurus::RenderGraphData"}, {"data", Json::object()}}})}}},
				{"proj_exports", {{"exports", Json::array({
					{{"id", "filter"}, {"uid", 1}, {"type", "neurus::RenderGraphNodeData"}},
					{{"id", "scene"}, {"uid", 2}, {"type", "neurus::RenderGraphData"}}})}}}
			}}
		}.dump();
		std::ofstream(store / "registry.json") << Json{
			{"schema_version", 1}, {"generation", 7},
			{"plugins", {{"test_tools", {{"manifest", manifest}, {"generation", 7}, {"enabled", true}}}}}
		}.dump();
		neurus::SetEnvironmentValue("NEURUS_PLUGIN_ROOT", store.string().c_str());
	}

	~OfflinePlugin()
	{
		neurus::SetEnvironmentValue("NEURUS_PLUGIN_ROOT", previousRoot.empty() ? nullptr : previousRoot.c_str());
		std::error_code ignored;
		fs::remove_all(root, ignored);
	}
};

std::string RunOffline(const std::vector<std::string>& arguments)
{
	testing::internal::CaptureStdout();
	const auto result = neurus::cli::RunCli(arguments);
	const auto output = testing::internal::GetCapturedStdout();
	EXPECT_EQ(result, 0) << output;
	return output;
}

} // namespace

TEST(CliPluginDiscovery, OfflineListAndInfoExposeTypedExports)
{
	OfflinePlugin plugin;
	const auto listed = Json::parse(RunOffline({"neurus", "plugins", "list", "--format", "json"}));
	ASSERT_EQ(listed.at("ok"), true);
	ASSERT_EQ(listed.at("plugins").size(), 1u);
	const auto& entry = listed.at("plugins").at(0);
	EXPECT_EQ(entry.at("namespace"), "test_tools");
	ASSERT_EQ(entry.at("exports").size(), 2u);
	EXPECT_EQ(entry.at("exports").at(0), Json({{"id", "test_tools:filter"}, {"uid", 1},
		{"type", "neurus::RenderGraphNodeData"}, {"source", "assets/library.neurus.json"}}));
	EXPECT_EQ(entry.at("exports").at(1), Json({{"id", "test_tools:scene"}, {"uid", 2},
		{"type", "neurus::RenderGraphData"}, {"source", "assets/library.neurus.json"}}));
	ASSERT_EQ(entry.at("contributions").size(), 2u);
	EXPECT_EQ(entry.at("contributions").at(0).at("kind"), "script");
	EXPECT_EQ(entry.at("contributions").at(1).at("kind"), "command");
	EXPECT_EQ(entry.at("contributions").at(0).at("id"), "launch");
	EXPECT_EQ(entry.at("contributions").at(1).at("id"), "inspect");

	const auto info = Json::parse(RunOffline({"neurus", "plugins", "info", "test_tools", "--format", "json"}));
	EXPECT_EQ(info.at("ok"), true);
	EXPECT_EQ(info.at("exports"), entry.at("exports"));
	EXPECT_EQ(info.at("contributions"), entry.at("contributions"));

	const auto listText = RunOffline({"neurus", "plugins", "list"});
	EXPECT_NE(listText.find("test_tools"), std::string::npos);
	EXPECT_NE(listText.find("test_tools:filter"), std::string::npos);
	EXPECT_NE(listText.find("neurus::RenderGraphNodeData"), std::string::npos);
	EXPECT_NE(listText.find("assets/library.neurus.json"), std::string::npos);
	EXPECT_NE(listText.find("launch"), std::string::npos);
	EXPECT_NE(listText.find("inspect"), std::string::npos);
	const auto infoText = RunOffline({"neurus", "plugins", "info", "test_tools"});
	EXPECT_NE(infoText.find("test_tools:scene"), std::string::npos);
	EXPECT_NE(infoText.find("neurus::RenderGraphData"), std::string::npos);
	EXPECT_NE(infoText.find("launch"), std::string::npos);
	EXPECT_NE(infoText.find("inspect"), std::string::npos);
	EXPECT_NE(infoText.find("assets/library.neurus.json"), std::string::npos);
}

TEST(CliPluginDiscovery, OfflineListAndInfoIncludeCatalogAndDescriptorDiagnostics)
{
	OfflinePlugin plugin;
	const auto store = plugin.root / "store";
	Json registry;
	std::ifstream(store / "registry.json") >> registry;
	registry["plugins"]["test_tools"]["pending_restart"] = true;
	std::ofstream(store / "registry.json") << registry.dump();

	const auto listed = Json::parse(RunOffline({"neurus", "plugins", "list", "--format", "json"}));
	ASSERT_EQ(listed.at("plugins").size(), 1u);
	const auto& entry = listed.at("plugins").at(0);
	EXPECT_TRUE(listed.contains("diagnostic"));
	EXPECT_TRUE(entry.contains("diagnostic"));
	EXPECT_TRUE(entry.contains("desired_enabled"));
	EXPECT_TRUE(entry.contains("generation"));
	EXPECT_EQ(entry.at("enabled"), false);
	EXPECT_EQ(entry.at("desired_enabled"), true);
	EXPECT_EQ(entry.at("pending_restart"), true);

	const auto info = Json::parse(RunOffline({"neurus", "plugins", "info", "test_tools", "--format", "json"}));
	EXPECT_EQ(info.at("diagnostic"), entry.at("diagnostic"));
	EXPECT_EQ(info.at("desired_enabled"), entry.at("desired_enabled"));
	EXPECT_EQ(info.at("generation"), entry.at("generation"));
	EXPECT_EQ(info.at("pending_restart"), entry.at("pending_restart"));
}
