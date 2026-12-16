#include "plugin/PluginManager.hpp"
#include "platform/PlatformProcess.hpp"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace
{
namespace fs = std::filesystem;
using Json = nlohmann::json;
using namespace neurus::plugin;

struct CatalogFiles
{
	fs::path root;
	fs::path store;
	fs::path package;
	Json manifest;

	CatalogFiles()
	{
		const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
		for (int attempt = 0; attempt < 100; ++attempt)
		{
			root = fs::current_path() / ("plugin-catalog-" + std::to_string(stamp) + "-" +
			                           std::to_string(attempt));
			if (fs::create_directory(root)) break;
		}
		if (!fs::is_directory(root)) throw std::runtime_error("Cannot reserve catalog test directory");
		store = root / "store";
		package = store / "test_tools" / "versions" / "1.0.0" / std::string(64, 'a');
		fs::create_directories(package / "assets" / "examples");
		manifest = {
			{"name", "test-tools"}, {"namespace", "test_tools"}, {"version", "1.0.0"},
			{"display_name", "Test Tools"}, {"python_root", "res/python"},
			{"manifest_digest", std::string(64, 'a')}, {"dependencies", Json::array()},
			{"contributions", Json::array()},
			{"libraries", Json::array({{{"source", "assets/first.neurus.json"}},
			                           {{"source", "assets/examples/second.neurus.json"}}})},
			{"exports", Json::array({
				{{"id", "test_tools:warm"}, {"uid", 1}, {"type", "neurus::ComputeShader"},
				 {"source", "assets/first.neurus.json"}},
				{{"id", "test_tools:node"}, {"uid", 2}, {"type", "neurus::RenderGraphNodeData"},
				 {"source", "assets/first.neurus.json"}},
				{{"id", "test_tools:graph"}, {"uid", 3}, {"type", "neurus::RenderGraphData"},
				 {"source", "assets/first.neurus.json"}},
				{{"id", "test_tools:cool"}, {"uid", 1}, {"type", "neurus::ComputeShader"},
				 {"source", "assets/examples/second.neurus.json"}}
			})}
		};
		// A catalog index must not deserialize or compile source resources just to list them.
		Write(package / "assets/first.neurus.json", R"({"project":{"m_resources":{"next_uid":4,"resources_":[{"key":1,"type":"neurus::ComputeShader","data":{"unloadable":true}},{"key":2,"type":"neurus::RenderGraphNodeData","data":{}},{"key":3,"type":"neurus::RenderGraphData","data":{}}]},"proj_exports":{"exports":[{"id":"warm","uid":1,"type":"neurus::ComputeShader"},{"id":"node","uid":2,"type":"neurus::RenderGraphNodeData"},{"id":"graph","uid":3,"type":"neurus::RenderGraphData"}]}}})");
		Write(package / "assets/examples/second.neurus.json", R"({"project":{"m_resources":{"next_uid":2,"resources_":[{"key":1,"type":"neurus::ComputeShader","data":{"unloadable":true}}]},"proj_exports":{"exports":[{"id":"cool","uid":1,"type":"neurus::ComputeShader"}]}}})");
		Publish();
	}
	~CatalogFiles() { std::error_code error; fs::remove_all(root, error); }
	CatalogFiles(const CatalogFiles&) = delete;
	CatalogFiles& operator=(const CatalogFiles&) = delete;

	static void Write(const fs::path& path, const std::string& text)
	{
		std::ofstream output(path);
		output << text;
		if (!output) throw std::runtime_error("Cannot write catalog fixture");
	}
	void Publish()
	{
		Write(package / "manifest.json", manifest.dump());
		Write(store / "registry.json", Json{{"schema_version", 1}, {"generation", 1},
			{"plugins", {{"test_tools", {{"manifest", manifest}, {"generation", 1},
			                              {"enabled", true}}}}}}.dump());
	}
	PluginManager Manager() const
	{
		return PluginManager(PluginPaths{store, {}, {}, root / "env", {}});
	}
};

TEST(PluginCatalogTest, IndexDoesNotConstructResources)
{
	CatalogFiles files;
	auto manager = files.Manager();
	const auto snapshot = manager.Snapshot();
	ASSERT_TRUE(snapshot.diagnostic.empty()) << snapshot.diagnostic;
	ASSERT_EQ(snapshot.plugins.size(), 1u);
	const auto& plugin = snapshot.plugins.front();
	ASSERT_TRUE(plugin.activeEnabled) << plugin.diagnostic;
	ASSERT_EQ(plugin.libraries.size(), 2u);
	ASSERT_EQ(plugin.exports.size(), 4u);
	EXPECT_EQ(plugin.exports[0].id, "test_tools:warm");
	EXPECT_EQ(plugin.exports[0].uid, 1);
	EXPECT_EQ(plugin.exports[0].type, "neurus::ComputeShader");
	EXPECT_EQ(plugin.exports[0].source, fs::path("assets/first.neurus.json"));
	EXPECT_EQ(plugin.exports[1].type, "neurus::RenderGraphNodeData");
	EXPECT_EQ(plugin.exports[2].type, "neurus::RenderGraphData");
	EXPECT_EQ(plugin.exports[3].uid, 1); // UIDs are document-local, not provider-wide.
	EXPECT_EQ(plugin.exports[3].source, fs::path("assets/examples/second.neurus.json"));
	// No shader or image loader can resolve the deliberately absent backing file here.
	EXPECT_EQ(plugin.packageRoot, files.package);
	EXPECT_EQ(PluginManager::ResolveAssetPath(plugin.packageRoot, plugin.exports[0].source),
	          files.package / "assets/first.neurus.json");
	EXPECT_EQ(PluginManager::ResolveAssetPath(plugin.packageRoot, plugin.exports[3].source),
	          files.package / "assets/examples/second.neurus.json");
	// Refresh consumes persisted typed metadata, not a second project parse.
	CatalogFiles::Write(files.package / "assets/first.neurus.json", "not a project");
	manager.Refresh();
	ASSERT_EQ(manager.Snapshot().plugins.size(), 1u);
	EXPECT_EQ(manager.Snapshot().plugins.front().exports.size(), 4u);
}

TEST(PluginLifecycleTest, StagedValidationUsesItsOwnStoreEnvironmentHealthAndLease)
{
	CatalogFiles files;
	const auto staged = files.root / "staged-env";
	struct RestoreEnvironment
	{
		std::string root = neurus::EnvironmentValue("NEURUS_PLUGIN_ROOT");
		std::string validation = neurus::EnvironmentValue("NEURUS_PLUGIN_VALIDATION_ENV");
		~RestoreEnvironment()
		{
			neurus::SetEnvironmentValue("NEURUS_PLUGIN_ROOT", root.empty() ? nullptr : root.c_str());
			neurus::SetEnvironmentValue("NEURUS_PLUGIN_VALIDATION_ENV",
				validation.empty() ? nullptr : validation.c_str());
		}
	} restore;
	ASSERT_TRUE(neurus::SetEnvironmentValue("NEURUS_PLUGIN_ROOT", files.store.string().c_str()));
	ASSERT_TRUE(neurus::SetEnvironmentValue("NEURUS_PLUGIN_VALIDATION_ENV", staged.string().c_str()));
	const auto paths = DefaultPluginPaths();
	EXPECT_EQ(paths.storeRoot, files.store);
	EXPECT_EQ(paths.environmentRoot, staged);
	CatalogFiles::Write(files.root / ".plugin-env-health.json",
		Json{{"healthy", false}, {"diagnostic", "staged environment needs repair"}}.dump());
	{
		auto manager = PluginManager(paths);
		EXPECT_EQ(manager.Snapshot().generation, 1u);
		EXPECT_NE(manager.Snapshot().diagnostic.find("staged environment needs repair"), std::string::npos);
		manager.BeginRuntimeLease();
		const auto leases = files.root / ".plugin-runtime-leases";
		EXPECT_TRUE(fs::is_directory(leases));
		manager.EndRuntimeLease();
	}
	ASSERT_TRUE(neurus::SetEnvironmentValue("NEURUS_PLUGIN_VALIDATION_ENV", nullptr));
	EXPECT_NE(DefaultPluginPaths().environmentRoot, staged);
}

TEST(PluginLifecycleTest, HealthRefreshWithoutGenerationChangeReportsRepairAndRecovery)
{
	CatalogFiles files;
	files.manifest["dependencies"] = Json::array({"example-runtime>=1"});
	files.Publish();
	auto manager = files.Manager();
	const auto before = manager.Snapshot();
	ASSERT_EQ(before.plugins.size(), 1u);
	ASSERT_TRUE(before.plugins.front().activeEnabled) << before.plugins.front().diagnostic;
	const auto health = files.root / ".plugin-env-health.json";
	CatalogFiles::Write(health, Json{{"healthy", false}, {"diagnostic", "incomplete environment"}}.dump());
	manager.Refresh();
	const auto broken = manager.Snapshot();
	EXPECT_EQ(broken.generation, before.generation);
	ASSERT_EQ(broken.plugins.size(), 1u);
	EXPECT_FALSE(broken.plugins.front().activeEnabled);
	EXPECT_NE(broken.diagnostic.find("incomplete environment"), std::string::npos);
	EXPECT_NE(broken.plugins.front().diagnostic.find("incomplete environment"), std::string::npos);
	CatalogFiles::Write(health, Json{{"healthy", true}}.dump());
	manager.Refresh();
	const auto recovered = manager.Snapshot();
	EXPECT_EQ(recovered.generation, before.generation);
	ASSERT_EQ(recovered.plugins.size(), 1u);
	EXPECT_TRUE(recovered.diagnostic.empty()) << recovered.diagnostic;
	EXPECT_TRUE(recovered.plugins.front().activeEnabled) << recovered.plugins.front().diagnostic;
}

TEST(PluginLifecycleTest, PythonProviderRevisionRequiresNewManagerAfterRefresh)
{
	CatalogFiles files;
	files.manifest["contributions"] = Json::array({
		{{"kind", "command"}, {"id", "run"}, {"label", "Run"}, {"entry", "tools:run"}}});
	files.Publish();
	auto active = files.Manager();
	ASSERT_EQ(active.Snapshot().plugins.size(), 1u);
	ASSERT_TRUE(active.Snapshot().plugins.front().activeEnabled)
		<< active.Snapshot().plugins.front().diagnostic;
	active.SetInterpreterActive(true);
	active.MarkPythonPackageLoaded("test_tools", files.manifest.at("manifest_digest").get<std::string>());
	files.manifest["manifest_digest"] = std::string(64, 'b');
	const auto revised = files.store / "test_tools" / "versions" / "1.0.0" / std::string(64, 'b');
	fs::create_directories(revised / "assets" / "examples");
	fs::copy_file(files.package / "assets/first.neurus.json", revised / "assets/first.neurus.json");
	fs::copy_file(files.package / "assets/examples/second.neurus.json",
	              revised / "assets/examples/second.neurus.json");
	CatalogFiles::Write(revised / "manifest.json", files.manifest.dump());
	CatalogFiles::Write(files.store / "registry.json", Json{{"schema_version", 1}, {"generation", 2},
		{"plugins", {{"test_tools", {{"manifest", files.manifest}, {"generation", 2},
		                              {"enabled", true}}}}}}.dump());
	active.Refresh();
	const auto pending = active.Snapshot();
	ASSERT_EQ(pending.plugins.size(), 1u);
	EXPECT_EQ(pending.generation, 2u);
	EXPECT_FALSE(pending.plugins.front().activeEnabled);
	EXPECT_TRUE(pending.plugins.front().pendingRestart);
	EXPECT_FALSE(active.Find("test_tools", ContributionKind::Command, "run").has_value());
	auto fresh = files.Manager();
	const auto restarted = fresh.Snapshot();
	ASSERT_EQ(restarted.plugins.size(), 1u);
	EXPECT_TRUE(restarted.plugins.front().activeEnabled) << restarted.plugins.front().diagnostic;
	EXPECT_FALSE(restarted.plugins.front().pendingRestart);
	EXPECT_TRUE(fresh.Find("test_tools", ContributionKind::Command, "run").has_value());
}

TEST(PluginLifecycleTest, ResourceOnlyProviderRefreshKeepsPinnedSnapshotWithoutRestart)
{
	CatalogFiles files;
	auto manager = files.Manager();
	manager.SetInterpreterActive(true);
	const auto before = manager.Snapshot();
	ASSERT_EQ(before.plugins.size(), 1u);
	ASSERT_TRUE(before.plugins.front().activeEnabled);
	ASSERT_EQ(before.plugins.front().exports.size(), 4u);
	ASSERT_EQ(before.plugins.front().libraries.size(), 2u);
	const auto oldDocument = before.plugins.front().libraries.front().document;
	ASSERT_TRUE(oldDocument);
	files.manifest["manifest_digest"] = std::string(64, 'b');
	const auto revised = files.store / "test_tools" / "versions" / "1.0.0" / std::string(64, 'b');
	fs::create_directories(revised / "assets" / "examples");
	fs::copy_file(files.package / "assets/first.neurus.json", revised / "assets/first.neurus.json");
	fs::copy_file(files.package / "assets/examples/second.neurus.json",
	              revised / "assets/examples/second.neurus.json");
	Json newDocument = Json::parse(std::ifstream(revised / "assets/first.neurus.json"));
	newDocument["project"]["m_resources"]["resources_"][0]["data"]["revision"] = 2;
	CatalogFiles::Write(revised / "assets/first.neurus.json", newDocument.dump());
	CatalogFiles::Write(revised / "manifest.json", files.manifest.dump());
	CatalogFiles::Write(files.store / "registry.json", Json{{"schema_version", 1}, {"generation", 2},
		{"plugins", {{"test_tools", {{"manifest", files.manifest}, {"generation", 2},
		                              {"enabled", true}}}}}}.dump());
	manager.Refresh();
	const auto after = manager.Snapshot();
	ASSERT_EQ(after.plugins.size(), 1u);
	EXPECT_EQ(after.generation, 2u);
	EXPECT_TRUE(after.plugins.front().activeEnabled) << after.plugins.front().diagnostic;
	EXPECT_FALSE(after.plugins.front().pendingRestart);
	EXPECT_EQ(after.plugins.front().manifestDigest, std::string(64, 'b'));
	EXPECT_EQ(before.plugins.front().manifestDigest, std::string(64, 'a'));
	EXPECT_EQ(before.plugins.front().exports.size(), 4u);
	ASSERT_EQ(after.plugins.front().libraries.size(), 2u);
	ASSERT_TRUE(after.plugins.front().libraries.front().document);
	EXPECT_FALSE((*oldDocument)["project"]["m_resources"]["resources_"][0]["data"].contains("revision"));
	EXPECT_EQ((*after.plugins.front().libraries.front().document)["project"]["m_resources"]
		["resources_"][0]["data"]["revision"], 2);
}

TEST(PluginLifecycleTest, NeverLoadedPythonPackageCanChangeWithActiveInterpreter)
{
	CatalogFiles files;
	files.manifest["contributions"] = Json::array({
		{{"kind", "command"}, {"id", "run"}, {"entry", "tools:run"}}});
	files.Publish();
	auto manager = files.Manager();
	manager.SetInterpreterActive(true);
	// Catalog presence and Python-capable contributions are not proof of import.
	files.manifest["manifest_digest"] = std::string(64, 'b');
	const auto revised = files.store / "test_tools" / "versions" / "1.0.0" / std::string(64, 'b');
	fs::create_directories(revised / "assets" / "examples");
	fs::copy_file(files.package / "assets/first.neurus.json", revised / "assets/first.neurus.json");
	fs::copy_file(files.package / "assets/examples/second.neurus.json",
	              revised / "assets/examples/second.neurus.json");
	CatalogFiles::Write(revised / "manifest.json", files.manifest.dump());
	CatalogFiles::Write(files.store / "registry.json", Json{{"schema_version", 1}, {"generation", 2},
		{"plugins", {{"test_tools", {{"manifest", files.manifest}, {"generation", 2},
		                              {"enabled", true}}}}}}.dump());
	manager.Refresh();
	const auto descriptor = manager.Info("test_tools");
	ASSERT_TRUE(descriptor);
	EXPECT_TRUE(descriptor->activeEnabled) << descriptor->diagnostic;
	EXPECT_FALSE(descriptor->pendingRestart);
	EXPECT_TRUE(manager.Find("test_tools", ContributionKind::Command, "run"));
}

TEST(PluginLifecycleTest, ProviderRangesRejectOutOfBoundsAndTrailingInvalidClauses)
{
	CatalogFiles files;
	for (const auto* invalid : {">=1,<2,", ">=1,<2,wat", ">=1,<2147483648",
	                            ">=1,<00000000002147483648", ">=1,<２", ">=1,<2.3x"})
	{
		SCOPED_TRACE(invalid);
		files.manifest["provider_dependencies"] = Json{{"common", invalid}};
		files.Publish();
		const auto manager = files.Manager();
		const auto descriptor = manager.Info("test_tools");
		ASSERT_TRUE(descriptor);
		EXPECT_FALSE(descriptor->activeEnabled);
		EXPECT_FALSE(descriptor->diagnostic.empty());
	}
}

TEST(PluginLifecycleTest, RegistryRejectsMalformedStandaloneProviderVersions)
{
	CatalogFiles files;
	for (const auto& invalid : {std::string("1.0.0suffix"), std::string("1.0.0+tag"),
	                            std::string("2147483648"), std::string("00000000002147483648"),
	                            std::string("1..2"), std::string("1.２")})
	{
		SCOPED_TRACE(invalid);
		Json manifest = files.manifest;
		manifest["version"] = invalid;
		const auto package = files.store / "test_tools" / "versions" / invalid / std::string(64, 'a');
		fs::create_directories(package / "assets" / "examples");
		fs::copy_file(files.package / "assets/first.neurus.json", package / "assets/first.neurus.json");
		fs::copy_file(files.package / "assets/examples/second.neurus.json",
			package / "assets/examples/second.neurus.json");
		CatalogFiles::Write(package / "manifest.json", manifest.dump());
		CatalogFiles::Write(files.store / "registry.json", Json{{"schema_version", 1},
			{"generation", 1}, {"plugins", {{"test_tools", {
				{"manifest", manifest}, {"generation", 1}, {"enabled", true}}}}}}.dump());
		const auto manager = files.Manager();
		const auto descriptor = manager.Info("test_tools");
		ASSERT_TRUE(descriptor);
		EXPECT_TRUE(descriptor->desiredEnabled);
		EXPECT_FALSE(descriptor->activeEnabled) << invalid;
		EXPECT_FALSE(descriptor->diagnostic.empty());
	}
}

TEST(PluginLifecycleTest, UnicodeLibrarySourceAndLeaseUseIsolatedStore)
{
	CatalogFiles files;
	const fs::path relative = fs::path("assets") / fs::path(u8"色彩") /
	                          fs::path(u8"例.neurus.json");
	const auto utf8Source = relative.generic_u8string();
	const std::string sourceName(utf8Source.begin(), utf8Source.end());
	const auto source = files.package / relative;
	fs::create_directories(source.parent_path());
	Json document = Json::parse(std::ifstream(files.package / "assets/first.neurus.json"));
	document["project"]["proj_exports"]["exports"] = Json::array({
		{{"id", "unicode"}, {"uid", 2}, {"type", "neurus::RenderGraphNodeData"}}});
	CatalogFiles::Write(source, document.dump());
	files.manifest["libraries"].push_back({{"source", sourceName}});
	files.manifest["exports"].push_back({{"id", "test_tools:unicode"}, {"uid", 2},
		{"type", "neurus::RenderGraphNodeData"}, {"source", sourceName}});
	files.Publish();
	auto manager = files.Manager();
	const auto snapshot = manager.Snapshot();
	ASSERT_EQ(snapshot.plugins.size(), 1u);
	ASSERT_TRUE(snapshot.plugins.front().activeEnabled) << snapshot.plugins.front().diagnostic;
	ASSERT_EQ(snapshot.plugins.front().libraries.size(), 3u);
	EXPECT_EQ(PluginManager::ResolveAssetPath(snapshot.plugins.front().packageRoot, relative), source);
	manager.BeginRuntimeLease();
	manager.BeginRuntimeLease();
	manager.Refresh();
	EXPECT_TRUE(manager.Snapshot().plugins.front().activeEnabled);
	manager.EndRuntimeLease();
	manager.EndRuntimeLease();
}

TEST(PluginLifecycleTest, CatalogRetainsDeclaredUnitAndHostTestModes)
{
	CatalogFiles files;
	const auto tests = files.package / "tests";
	fs::create_directories(tests);
	CatalogFiles::Write(tests / "test_smoke.py", "import unittest\nclass Smoke(unittest.TestCase):\n    def test_ok(self): self.assertTrue(True)\n");
	for (const auto* mode : {"unit", "host"})
	{
		SCOPED_TRACE(mode);
		files.manifest["tests"] = {{"path", "tests"}, {"pattern", "test_*.py"},
		                           {"runner", "unittest"}, {"mode", mode}};
		files.Publish();
		auto manager = files.Manager();
		const auto descriptor = manager.Info("test_tools");
		ASSERT_TRUE(descriptor);
		ASSERT_TRUE(descriptor->activeEnabled) << descriptor->diagnostic;
		ASSERT_TRUE(descriptor->testsPath);
		EXPECT_EQ(*descriptor->testsPath, fs::path("tests"));
		EXPECT_EQ(descriptor->testsMode, mode);
		EXPECT_EQ(descriptor->testsRunner, "unittest");
	}
	files.manifest["tests"]["mode"] = "unknown";
	files.Publish();
	auto manager = files.Manager();
	const auto invalid = manager.Info("test_tools");
	ASSERT_TRUE(invalid);
	EXPECT_FALSE(invalid->activeEnabled) << "Invalid test modes must not silently dispatch in the embedded host";
	EXPECT_FALSE(invalid->diagnostic.empty());
}

TEST(PluginLifecycleTest, ProviderDependenciesBlockMissingAndInactiveProviders)
{
	CatalogFiles files;
	// The consumer sorts before its provider; neither lexical ordering nor
	// Python requirements can stand in for the declared provider range.
	const auto consumer = files.store / "alpha" / "versions" / "1.0.0" / std::string(64, 'a');
	const auto provider = files.store / "common" / "versions" / "1.5.0" / std::string(64, 'b');
	fs::create_directories(consumer / "assets" / "examples");
	fs::create_directories(provider / "assets" / "examples");
	for (const auto* source : {"assets/first.neurus.json", "assets/examples/second.neurus.json"})
	{
		fs::copy_file(files.package / source, consumer / source);
		fs::copy_file(files.package / source, provider / source);
	}
	Json dependent = files.manifest;
	dependent["name"] = "alpha";
	dependent["namespace"] = "alpha";
	dependent["provider_dependencies"] = Json{{"common", ">=1.2,<2"}};
	for (auto& item : dependent["exports"])
		item["id"] = "alpha:" + item["id"].get<std::string>().substr(std::string("test_tools:").size());
	Json common = files.manifest;
	common["name"] = "common";
	common["namespace"] = "common";
	common["version"] = "1.5.0";
	common["manifest_digest"] = std::string(64, 'b');
	for (auto& item : common["exports"])
		item["id"] = "common:" + item["id"].get<std::string>().substr(std::string("test_tools:").size());
	CatalogFiles::Write(consumer / "manifest.json", dependent.dump());
	CatalogFiles::Write(provider / "manifest.json", common.dump());
	const auto registry = files.store / "registry.json";
	const auto publish = [&](bool includeProvider, bool enabled) {
		Json installed = {{"alpha", {{"manifest", dependent}, {"generation", 1}, {"enabled", true}}}};
		if (includeProvider)
			installed["common"] = {{"manifest", common}, {"generation", 1}, {"enabled", enabled}};
		CatalogFiles::Write(registry, Json{{"schema_version", 1}, {"generation", 1},
		                                   {"plugins", installed}}.dump());
	};
	publish(false, false);
	auto manager = files.Manager();
	const auto missing = manager.Info("alpha");
	ASSERT_TRUE(missing);
	EXPECT_FALSE(missing->activeEnabled) << "A missing declared provider must block its consumer";
	EXPECT_FALSE(missing->diagnostic.empty());
	publish(true, false);
	manager.Refresh();
	const auto inactive = manager.Info("alpha");
	ASSERT_TRUE(inactive);
	EXPECT_FALSE(inactive->activeEnabled) << "A disabled declared provider must block its consumer";
	EXPECT_FALSE(manager.Find("alpha", ContributionKind::Command, "run"));
	publish(true, true);
	manager.Refresh();
	const auto ready = manager.Snapshot();
	ASSERT_EQ(ready.plugins.size(), 2u);
	const auto providerIndex = std::find_if(ready.plugins.begin(), ready.plugins.end(),
		[](const PluginDescriptor& item) { return item.nameSpace == "common"; });
	const auto consumerIndex = std::find_if(ready.plugins.begin(), ready.plugins.end(),
		[](const PluginDescriptor& item) { return item.nameSpace == "alpha"; });
	ASSERT_NE(providerIndex, ready.plugins.end());
	ASSERT_NE(consumerIndex, ready.plugins.end());
	EXPECT_TRUE(providerIndex->activeEnabled) << providerIndex->diagnostic;
	EXPECT_TRUE(consumerIndex->activeEnabled) << consumerIndex->diagnostic;
}

TEST(PluginLifecycleTest, ProviderVersionsOrderAndCycles)
{
	CatalogFiles files;
	const auto commonRoot = files.store / "common" / "versions" / "1.5.0" / std::string(64, 'b');
	fs::create_directories(commonRoot);
	Json common = files.manifest;
	common["namespace"] = "common";
	common["version"] = "1.5.0";
	common["manifest_digest"] = std::string(64, 'b');
	common["libraries"] = Json::array();
	common["exports"] = Json::array();
	CatalogFiles::Write(commonRoot / "manifest.json", common.dump());
	files.manifest["provider_dependencies"] = Json{{"common", ">=1.2,<2"}};
	files.Publish();
	const auto publish = [&](bool enabled) {
		CatalogFiles::Write(files.store / "registry.json", Json{{"schema_version", 1}, {"generation", 1},
			{"plugins", {{"test_tools", {{"manifest", files.manifest}, {"generation", 1}, {"enabled", true}}},
			             {"common", {{"manifest", common}, {"generation", 1}, {"enabled", enabled}}}}}}.dump());
	};
	publish(true);
	auto manager = files.Manager();
	const auto ready = manager.Snapshot();
	ASSERT_EQ(ready.plugins.size(), 2u);
	EXPECT_EQ(ready.plugins[0].nameSpace, "common");
	EXPECT_EQ(ready.plugins[1].nameSpace, "test_tools");
	EXPECT_EQ(ready.plugins[1].providerDependencies.at("common"), ">=1.2,<2");
	EXPECT_TRUE(ready.plugins[1].activeEnabled) << ready.plugins[1].diagnostic;
	common["version"] = "2.0.0";
	const auto incompatibleRoot = files.store / "common" / "versions" / "2.0.0" / std::string(64, 'b');
	fs::create_directories(incompatibleRoot);
	CatalogFiles::Write(incompatibleRoot / "manifest.json", common.dump());
	publish(true);
	manager.Refresh();
	EXPECT_FALSE(manager.Info("test_tools")->activeEnabled);
	EXPECT_NE(manager.Info("test_tools")->diagnostic.find("Incompatible"), std::string::npos);
	common["version"] = "1.5.0";
	common["provider_dependencies"] = Json{{"test_tools", ">=1,<2"}};
	common["manifest_digest"] = std::string(64, 'c');
	const auto cycleRoot = commonRoot.parent_path() / std::string(64, 'c');
	fs::create_directories(cycleRoot);
	CatalogFiles::Write(cycleRoot / "manifest.json", common.dump());
	publish(true);
	manager.Refresh();
	EXPECT_FALSE(manager.Info("test_tools")->activeEnabled);
	EXPECT_FALSE(manager.Info("common")->activeEnabled);
	EXPECT_NE(manager.Info("test_tools")->diagnostic.find("cycle"), std::string::npos)
		<< manager.Snapshot().diagnostic;
}

TEST(PluginCatalogTest, PinsParsedOrdinaryDocumentAcrossRefreshAndSourceReplacement)
{
	CatalogFiles files;
	auto manager = files.Manager();
	const auto before = manager.Snapshot();
	ASSERT_EQ(before.plugins.size(), 1u);
	ASSERT_TRUE(before.plugins.front().activeEnabled) << before.plugins.front().diagnostic;
	ASSERT_EQ(before.plugins.front().libraries.size(), 2u);
	const auto first = before.plugins.front().libraries[0].document;
	const auto second = before.plugins.front().libraries[1].document;
	ASSERT_TRUE(first);
	ASSERT_TRUE(second);
	ASSERT_NE(first, second);
	const auto& project = first->at("project");
	ASSERT_TRUE(project.is_object());
	EXPECT_EQ(project.at("proj_exports").at("exports").at(0).at("id"), "warm");
	EXPECT_EQ(project.at("m_resources").at("resources_").at(0).at("key"), 1);
	EXPECT_EQ(project.at("m_resources").at("resources_").at(0).at("data").at("unloadable"), true);
	EXPECT_EQ(second->at("project").at("proj_exports").at("exports").at(0).at("id"), "cool");

	// The indexed revision is immutable: replacing the source on disk must not
	// turn the descriptor into a different project or trigger a second parse.
	CatalogFiles::Write(files.package / "assets/first.neurus.json", "not a project");
	manager.Refresh();
	const auto after = manager.Snapshot();
	ASSERT_EQ(after.plugins.size(), 1u);
	ASSERT_TRUE(after.plugins.front().activeEnabled) << after.plugins.front().diagnostic;
	ASSERT_EQ(after.plugins.front().libraries.size(), 2u);
	EXPECT_EQ(after.plugins.front().libraries[0].document, first);
	EXPECT_EQ(after.plugins.front().libraries[1].document, second);
	EXPECT_EQ(first->at("project").at("proj_exports").at("exports").at(0).at("id"), "warm");
	EXPECT_EQ(after.plugins.front().exports[0].uid, 1);
}

TEST(PluginCatalogTest, MultiLibraryTypedIdsCollideWithBothSourcePaths)
{
	CatalogFiles files;
	for (const std::string id : {"test_tools:warm", "test_tools:Warm"})
	{
		SCOPED_TRACE(id);
		files.manifest["exports"][3]["id"] = id;
		files.manifest["exports"][3]["type"] = "neurus::RenderGraphNodeData";
		files.Publish();
		auto manager = files.Manager();
		const auto snapshot = manager.Snapshot();
		ASSERT_EQ(snapshot.plugins.size(), 1u);
		EXPECT_FALSE(snapshot.plugins.front().activeEnabled);
		const auto& diagnostic = snapshot.plugins.front().diagnostic;
		EXPECT_NE(diagnostic.find("assets/first.neurus.json"), std::string::npos) << diagnostic;
		EXPECT_NE(diagnostic.find("assets/examples/second.neurus.json"), std::string::npos)
			<< diagnostic;
	}
}

TEST(PluginCatalogTest, RejectsUnsafeSourceAndStaleExportMetadata)
{
	CatalogFiles files;
	const auto valid = files.manifest;
	for (const auto& badSource : {"../first.neurus.json", "assets/./first.neurus.json",
	                              "assets/FIRST.neurus.json"})
	{
		SCOPED_TRACE(badSource);
		files.manifest = valid;
		files.manifest["libraries"][0]["source"] = badSource;
		files.manifest["exports"][0]["source"] = badSource;
		files.Publish();
		const auto snapshot = files.Manager().Snapshot();
		ASSERT_EQ(snapshot.plugins.size(), 1u);
		EXPECT_FALSE(snapshot.plugins.front().activeEnabled);
	}
	for (const auto& bad : {Json{{"uid", 999}}, Json{{"type", "neurus::ImageData"}},
	                        Json{{"source", "assets/examples/second.neurus.json"}}})
	{
		files.manifest = valid;
		for (auto it = bad.begin(); it != bad.end(); ++it)
			files.manifest["exports"][0][it.key()] = it.value();
		files.Publish();
		const auto snapshot = files.Manager().Snapshot();
		ASSERT_EQ(snapshot.plugins.size(), 1u);
		EXPECT_FALSE(snapshot.plugins.front().activeEnabled) << bad.dump();
	}
}

TEST(PluginCatalogTest, RejectsMatchingUnregisteredArchiveType)
{
	CatalogFiles files;
	auto document = Json::parse(std::ifstream(files.package / "assets/first.neurus.json"));
	document["project"]["m_resources"]["resources_"][0]["type"] = "neurus::NotRegistered";
	document["project"]["proj_exports"]["exports"][0]["type"] = "neurus::NotRegistered";
	files.manifest["exports"][0]["type"] = "neurus::NotRegistered";
	CatalogFiles::Write(files.package / "assets/first.neurus.json", document.dump());
	files.Publish();
	const auto snapshot = files.Manager().Snapshot();
	ASSERT_EQ(snapshot.plugins.size(), 1u);
	EXPECT_FALSE(snapshot.plugins.front().activeEnabled);
	EXPECT_NE(snapshot.plugins.front().diagnostic.find("neurus::NotRegistered"), std::string::npos)
		<< snapshot.plugins.front().diagnostic;
}

TEST(PluginCatalogTest, RejectsUnknownUnexportedResourceType)
{
	CatalogFiles files;
	const auto source = files.package / "assets/first.neurus.json";
	auto document = Json::parse(std::ifstream(source));
	document["project"]["m_resources"]["resources_"].push_back(
		{{"key", 4}, {"type", "neurus::NotRegistered"}, {"data", Json::object()}});
	document["project"]["m_resources"]["next_uid"] = 5;
	CatalogFiles::Write(source, document.dump());
	const auto snapshot = files.Manager().Snapshot();
	ASSERT_EQ(snapshot.plugins.size(), 1u);
	EXPECT_FALSE(snapshot.plugins.front().activeEnabled);
	EXPECT_NE(snapshot.plugins.front().diagnostic.find("neurus::NotRegistered"), std::string::npos)
		<< snapshot.plugins.front().diagnostic;
}

TEST(PluginCatalogTest, IndexesLocalExportWithUnresolvedTypedExternalDependency)
{
	CatalogFiles files;
	const auto source = files.package / "assets/first.neurus.json";
	auto document = Json::parse(std::ifstream(source));
	document["project"]["m_resources"]["resources_"].push_back(
		{{"key", 4}, {"type", "neurus::ImageData"}, {"external", "other_provider:noise"}});
	document["project"]["m_resources"]["next_uid"] = 5;
	CatalogFiles::Write(source, document.dump());
	const auto snapshot = files.Manager().Snapshot();
	ASSERT_EQ(snapshot.plugins.size(), 1u);
	ASSERT_TRUE(snapshot.plugins.front().activeEnabled) << snapshot.plugins.front().diagnostic;
	EXPECT_EQ(snapshot.plugins.front().exports.size(), 4u);
	ASSERT_FALSE(snapshot.plugins.front().libraries.empty());
	ASSERT_TRUE(snapshot.plugins.front().libraries[0].document);
	EXPECT_EQ(snapshot.plugins.front().libraries[0].document->at("project")
		.at("m_resources").at("resources_").at(3).at("external"), "other_provider:noise");
}

TEST(PluginCatalogTest, RejectsInvalidExternalRecordsAndExternalExportRoot)
{
	CatalogFiles files;
	const auto source = files.package / "assets/first.neurus.json";
	const auto original = Json::parse(std::ifstream(source));
	const auto originalManifest = files.manifest;
	const Json base = {{"key", 4}, {"type", "neurus::ImageData"},
	                   {"external", "other_provider:noise"}};
	for (const auto& [record, exportRoot] : std::vector<std::pair<Json, bool>>{
		{Json{{"key", 4}, {"type", "neurus::ImageData"},
		      {"external", "other_provider:noise"}, {"data", Json::object()}}, false},
		{Json{{"key", 4}, {"type", "neurus::ImageData"}}, false},
		{Json{{"key", 4}, {"type", "neurus::ImageData"}, {"external", ":noise"}}, false},
		{Json{{"key", 4}, {"type", "neurus::ImageData"}, {"external", "other_provider:"}}, false},
		{Json{{"key", 4}, {"type", "neurus::ImageData"}, {"external", "other_provider:noise:more"}}, false},
		{Json{{"key", 4}, {"type", "neurus::ImageData"}, {"external", "bad-provider:noise"}}, false},
		{Json{{"key", 4}, {"type", "neurus::ImageData"}, {"external", "other_provider:bad-id"}}, false},
		{Json{{"key", 4}, {"type", "neurus::ImageData"}, {"external", 42}}, false},
		{base, true},
	})
	{
		SCOPED_TRACE(record.dump());
		files.manifest = originalManifest;
		auto document = original;
		document["project"]["m_resources"]["resources_"].push_back(record);
		document["project"]["m_resources"]["next_uid"] = 5;
		if (exportRoot)
		{
			document["project"]["proj_exports"]["exports"].push_back(
				{{"id", "external_root"}, {"uid", 4}, {"type", "neurus::ImageData"}});
			files.manifest["exports"].push_back(
				{{"id", "test_tools:external_root"}, {"uid", 4},
				 {"type", "neurus::ImageData"}, {"source", "assets/first.neurus.json"}});
		}
		CatalogFiles::Write(source, document.dump());
		files.Publish();
		const auto snapshot = files.Manager().Snapshot();
		ASSERT_EQ(snapshot.plugins.size(), 1u);
		EXPECT_FALSE(snapshot.plugins.front().activeEnabled) << record.dump();
		EXPECT_NE(snapshot.plugins.front().diagnostic.find("assets/first.neurus.json"),
		           std::string::npos) << snapshot.plugins.front().diagnostic;
	}
}

TEST(PluginCatalogTest, RejectsStrayFieldsInLocalAndExternalResourceRecords)
{
	CatalogFiles files;
	const auto source = files.package / "assets/first.neurus.json";
	const auto original = Json::parse(std::ifstream(source));
	for (const bool external : {false, true})
	{
		SCOPED_TRACE(external ? "external record" : "local data record");
		auto document = original;
		if (external)
		{
			document["project"]["m_resources"]["resources_"].push_back(
				{{"key", 4}, {"type", "neurus::ImageData"},
				 {"external", "other_provider:noise"}, {"unexpected", "stray"}});
			document["project"]["m_resources"]["next_uid"] = 5;
		}
		else
			document["project"]["m_resources"]["resources_"][0]["unexpected"] = "stray";
		CatalogFiles::Write(source, document.dump());
		files.Publish();
		const auto snapshot = files.Manager().Snapshot();
		ASSERT_EQ(snapshot.plugins.size(), 1u);
		EXPECT_FALSE(snapshot.plugins.front().activeEnabled) << snapshot.plugins.front().diagnostic;
		EXPECT_NE(snapshot.plugins.front().diagnostic.find("assets/first.neurus.json"),
		           std::string::npos) << snapshot.plugins.front().diagnostic;
	}
}

TEST(PluginCatalogTest, EnforcesResourceUidAndAllocatorBoundary)
{
	CatalogFiles files;
	const auto source = files.package / "assets/first.neurus.json";
	const auto original = Json::parse(std::ifstream(source));
	const auto manifest = files.manifest;
	constexpr auto maxUid = 2147483647LL;
	for (const bool exportMaximum : {false, true})
	{
		SCOPED_TRACE(exportMaximum);
		files.manifest = manifest;
		auto document = original;
		document["project"]["m_resources"]["resources_"][0]["key"] = maxUid;
		if (exportMaximum)
		{
			document["project"]["proj_exports"]["exports"][0]["uid"] = maxUid;
			files.manifest["exports"][0]["uid"] = maxUid;
		}
		document["project"]["m_resources"]["next_uid"] = maxUid;
		CatalogFiles::Write(source, document.dump());
		files.Publish();
		const auto snapshot = files.Manager().Snapshot();
		ASSERT_EQ(snapshot.plugins.size(), 1u);
		EXPECT_FALSE(snapshot.plugins.front().activeEnabled);
	}
	for (const auto& bad : {Json(), Json(true), Json(2147483648LL), Json(3)})
	{
		SCOPED_TRACE(bad.dump());
		files.manifest = manifest;
		auto document = original;
		if (bad.is_null()) document["project"]["m_resources"].erase("next_uid");
		else document["project"]["m_resources"]["next_uid"] = bad;
		CatalogFiles::Write(source, document.dump());
		files.Publish();
		const auto snapshot = files.Manager().Snapshot();
		ASSERT_EQ(snapshot.plugins.size(), 1u);
		EXPECT_FALSE(snapshot.plugins.front().activeEnabled);
	}
	files.manifest = manifest;
	auto boundary = original;
	boundary["project"]["m_resources"]["resources_"][0]["key"] = maxUid - 1;
	boundary["project"]["proj_exports"]["exports"][0]["uid"] = maxUid - 1;
	boundary["project"]["m_resources"]["next_uid"] = maxUid;
	files.manifest["exports"][0]["uid"] = maxUid - 1;
	CatalogFiles::Write(source, boundary.dump());
	files.Publish();
	const auto snapshot = files.Manager().Snapshot();
	ASSERT_EQ(snapshot.plugins.size(), 1u);
	EXPECT_TRUE(snapshot.plugins.front().activeEnabled) << snapshot.plugins.front().diagnostic;
}

TEST(PluginCatalogTest, RejectsDuplicateReplacingMissingExportWithEqualCount)
{
	CatalogFiles files;
	// The persisted index correctly advertises A,B; the ordinary document now
	// contains A,A. An equal export count cannot establish that B still exists.
	const auto source = files.package / "assets/first.neurus.json";
	auto document = Json::parse(std::ifstream(source));
	document["project"]["proj_exports"]["exports"][1] =
		document["project"]["proj_exports"]["exports"][0];
	CatalogFiles::Write(source, document.dump());
	const auto snapshot = files.Manager().Snapshot();
	ASSERT_EQ(snapshot.plugins.size(), 1u);
	EXPECT_FALSE(snapshot.plugins.front().activeEnabled);
	EXPECT_NE(snapshot.plugins.front().diagnostic.find("assets/first.neurus.json"),
	           std::string::npos) << snapshot.plugins.front().diagnostic;
}

TEST(PluginCatalogTest, RejectsMalformedUidsAndExportShapes)
{
	CatalogFiles files;
	const auto originalManifest = files.manifest;
	const auto source = files.package / "assets/first.neurus.json";
	const auto original = Json::parse(std::ifstream(source));
	for (const auto& bad : {Json(true), Json(2147483648LL)})
	{
		SCOPED_TRACE(bad.dump());
		for (const bool inDocument : {false, true})
		{
			files.manifest = originalManifest;
			auto document = original;
			if (inDocument)
				document["project"]["proj_exports"]["exports"][0]["uid"] = bad;
			else
				files.manifest["exports"][0]["uid"] = bad;
			CatalogFiles::Write(source, document.dump());
			files.Publish();
			const auto snapshot = files.Manager().Snapshot();
			ASSERT_EQ(snapshot.plugins.size(), 1u);
			EXPECT_FALSE(snapshot.plugins.front().activeEnabled) << bad.dump();
		}
	}
	for (const auto& malformed : {Json::array(), Json{{"id", "warm"}, {"uid", 1}},
	                              Json{{"id", "warm"}, {"uid", 1},
	                                   {"type", "neurus::ComputeShader"}, {"body", Json::object()}}})
	{
		SCOPED_TRACE(malformed.dump());
		files.manifest = originalManifest;
		auto document = original;
		document["project"]["proj_exports"]["exports"][0] = malformed;
		CatalogFiles::Write(source, document.dump());
		files.Publish();
		const auto snapshot = files.Manager().Snapshot();
		ASSERT_EQ(snapshot.plugins.size(), 1u);
		EXPECT_FALSE(snapshot.plugins.front().activeEnabled);
	}
	for (const auto& bad : {Json(true), Json(2147483648LL)})
	{
		SCOPED_TRACE(bad.dump());
		files.manifest = originalManifest;
		auto document = original;
		document["project"]["m_resources"]["resources_"][0]["key"] = bad;
		CatalogFiles::Write(source, document.dump());
		files.Publish();
		const auto snapshot = files.Manager().Snapshot();
		ASSERT_EQ(snapshot.plugins.size(), 1u);
		EXPECT_FALSE(snapshot.plugins.front().activeEnabled);
	}
}
} // namespace
