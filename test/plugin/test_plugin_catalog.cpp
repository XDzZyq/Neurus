#include "plugin/PluginManager.hpp"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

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
