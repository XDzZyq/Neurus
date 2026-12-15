#include <gtest/gtest.h>

#include "script/ScriptEngine.hpp"
#include "script/ScriptPolicy.hpp"
#include "app/ApplicationCore.hpp"
#include "command/Commands.hpp"
#include "editor/Editor.hpp"
#include "plugin/PluginManager.hpp"
#include "platform/PlatformProcess.hpp"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <utility>

namespace
{

struct PluginFiles
{
	std::filesystem::path root;
	std::filesystem::path python;
	PluginFiles()
	{
		root = std::filesystem::temp_directory_path() / "neurus_plugin_entry_test";
		python = root / "res" / "python";
		std::filesystem::create_directories(python);
		std::ofstream(python / "__init__.py") << "from .shared import VALUE\n";
		std::ofstream(python / "shared.py") << "VALUE = 17\n";
		std::ofstream(python / "tools.py") <<
			"import argparse\n"
			"from . import VALUE\n"
			"def invoke(ctx, argv):\n"
			"    parser = argparse.ArgumentParser()\n"
			"    parser.add_argument('--text')\n"
			"    args = parser.parse_args(argv)\n"
			"    print(args.text)\n"
			"    return {'text': args.text, 'value': VALUE, 'config': ctx['config']['x'], 'provider': ctx['provider']}\n"
			"def invalid(ctx, argv):\n"
			"    return object()\n"
			"def huge_exit(ctx, argv):\n"
			"    raise SystemExit(10 ** 100)\n";
	}
	~PluginFiles() { std::filesystem::remove_all(root); }
};

neurus::ScriptEntryRequest Request(const PluginFiles& files)
{
	neurus::ScriptEntryRequest request;
	request.nameSpace = "entry_test";
	request.version = "1.0.0";
	request.contribution = "invoke";
	request.entry = "tools:invoke";
	request.pythonRoot = files.python.string();
	request.resourceRoot = files.root.string();
	request.source = "cli";
	request.config = {{"x", 23}};
	request.argv = {"--text", "a b;$(echo untouched)"};
	request.command = true;
	return request;
}

struct LifecycleFiles
{
	using Json = nlohmann::json;
	std::filesystem::path root;
	std::filesystem::path store;
	Json provider;

	LifecycleFiles()
	{
		root = std::filesystem::temp_directory_path() /
			("neurus_python_lifecycle_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
		store = root / "store";
		std::filesystem::create_directories(store);
		provider = Manifest("lifecycle_provider", 'a', Json::object(), Json::array());
	}
	~LifecycleFiles() { std::error_code error; std::filesystem::remove_all(root, error); }

	static Json Manifest(const std::string& name, char digest, Json dependencies, Json contributions)
	{
		return {{"name", name}, {"namespace", name}, {"version", "1.0.0"},
			{"display_name", name}, {"manifest_digest", std::string(64, digest)},
			{"python_root", "res/python"}, {"dependencies", Json::array()},
			{"provider_dependencies", std::move(dependencies)}, {"contributions", std::move(contributions)},
			{"libraries", Json::array()}, {"exports", Json::array()}};
	}
	static void Write(const std::filesystem::path& path, const std::string& value)
	{
		std::filesystem::create_directories(path.parent_path());
		std::ofstream(path) << value;
	}
	std::filesystem::path Package(const Json& manifest) const
	{
		return store / manifest.at("namespace").get<std::string>() / "versions" /
			manifest.at("version").get<std::string>() / manifest.at("manifest_digest").get<std::string>();
	}
	void Publish(const Json& providerManifest, const Json* consumer, int generation, bool pending = false) const
	{
		Json plugins = {{"lifecycle_provider", {{"manifest", providerManifest},
			{"generation", generation}, {"enabled", true}, {"pending_restart", pending}}}};
		if (consumer)
			plugins["lifecycle_consumer"] = {{"manifest", *consumer},
				{"generation", generation}, {"enabled", true}};
		Write(store / "registry.json", Json{{"schema_version", 1}, {"generation", generation},
			{"plugins", plugins}}.dump());
	}
	Json Revision(char digest, int value) const
	{
		Json manifest = provider;
		manifest["manifest_digest"] = std::string(64, digest);
		Write(Package(manifest) / "res/python/__init__.py",
			"VALUE = " + std::to_string(value) + "\n");
		Write(Package(manifest) / "res/python/tools.py",
			"def run(ctx, argv): return {'value': " + std::to_string(value) + "}\n");
		Write(Package(manifest) / "manifest.json", manifest.dump());
		return manifest;
	}
};

void CreateStagedVenv(const std::filesystem::path& root)
{
	const auto python = neurus::plugin::DefaultPluginPaths().pythonExecutable;
	const auto result = neurus::RunCapturedProcess(python,
		{"-m", "venv", root.string()}, std::chrono::seconds(60));
	if (result.exitCode != 0 || result.timedOut)
		throw std::runtime_error("Cannot create staged Python environment: " + result.error);
}

bool IsWithin(const std::filesystem::path& path, const std::filesystem::path& root)
{
	const auto relative = path.lexically_normal().lexically_relative(root.lexically_normal());
	return !relative.empty() && !relative.is_absolute() && *relative.begin() != "..";
}

} // namespace

TEST(PluginEntry, PreservesArgvConfigAndPrivateRelativeImports)
{
	PluginFiles files;
	neurus::ScriptEngine engine;
	ASSERT_TRUE(engine.Initialize());
	const auto result = engine.InvokeEntry(Request(files));
	ASSERT_TRUE(result.ok) << engine.LastRunMessage();
	EXPECT_EQ(result.value["text"], "a b;$(echo untouched)");
	EXPECT_EQ(result.value["value"], 17);
	EXPECT_EQ(result.value["config"], 23);
	EXPECT_EQ(result.value["provider"], "entry_test");
	EXPECT_TRUE(engine.RunStringChecked("import sys; assert not any(p.endswith('neurus_plugin_entry_test/res/python') for p in sys.path)"));
	engine.Shutdown();
}

TEST(PluginEntry, HandlesArgparseHelpFailureAndInvalidResult)
{
	PluginFiles files;
	neurus::ScriptEngine engine;
	ASSERT_TRUE(engine.Initialize());
	auto request = Request(files);
	request.argv = {"--help"};
	const auto help = engine.InvokeEntry(request);
	EXPECT_TRUE(help.ok);
	EXPECT_TRUE(help.help);
	request.argv = {"--unknown"};
	EXPECT_FALSE(engine.InvokeEntry(request).ok);
	request.entry = "tools:invalid";
	request.argv.clear();
	EXPECT_FALSE(engine.InvokeEntry(request).ok);
	request.entry = "tools:huge_exit";
	request.contribution = "huge_exit";
	EXPECT_FALSE(engine.InvokeEntry(request).ok);
	EXPECT_NE(engine.LastRunMessage().find("entry_test:huge_exit"), std::string::npos);
	request.entry = "tools:invoke";
	request.contribution = "invoke";
	request.argv = {"--text", "still running"};
	EXPECT_TRUE(engine.InvokeEntry(request).ok) << engine.LastRunMessage();
	engine.Shutdown();
}

TEST(PluginEntry, IsolatesSameModuleNameAcrossNamespaces)
{
	PluginFiles files;
	const auto secondPython = files.root / "other" / "res" / "python";
	std::filesystem::create_directories(secondPython);
	std::ofstream(secondPython / "tools.py") <<
		"def invoke(ctx, argv):\n"
		"    return {'text': argv[1], 'value': 99, 'config': ctx['config']['x']}\n";
	neurus::ScriptEngine engine;
	ASSERT_TRUE(engine.Initialize());
	auto first = Request(files);
	ASSERT_TRUE(engine.InvokeEntry(first).ok) << engine.LastRunMessage();
	auto second = first;
	second.nameSpace = "entry_other";
	second.pythonRoot = secondPython.string();
	const auto result = engine.InvokeEntry(second);
	ASSERT_TRUE(result.ok) << engine.LastRunMessage();
	EXPECT_EQ(result.value["value"], 99);
	EXPECT_EQ(engine.InvokeEntry(first).value["value"], 17);
	engine.Shutdown();
}

TEST(PluginEntry, ImportsOnlyInsideInvocationsPolicyScope)
{
	PluginFiles files;
	neurus::ScriptEngine engine;
	ASSERT_TRUE(engine.Initialize());
	auto request = Request(files);
	request.nameSpace = "entry_policy";
	const auto denied = neurus::ScriptPolicy::Sandboxed((files.root / "unrelated").string());
	EXPECT_FALSE(engine.InvokeEntry(request, nullptr, &denied).ok);
	auto allowed = neurus::ScriptPolicy::Sandboxed(files.root.string());
	allowed.readRoots.push_back(files.root.string());
	EXPECT_TRUE(engine.InvokeEntry(request, nullptr, &allowed).ok) << engine.LastRunMessage();
	engine.Shutdown();
}

TEST(PluginEntry, NamedProviderPackageImportsFromSiblingWithoutGlobalPythonPath)
{
	PluginFiles files;
	const auto providerRoot = files.root / "provider" / "res" / "python";
	std::filesystem::create_directories(providerRoot);
	std::ofstream(providerRoot / "__init__.py") << "VALUE = 37\n";
	std::ofstream(providerRoot / "tools.py") <<
		"import neurus_plugins.entry_provider as provider\n"
		"def invoke(ctx, argv):\n"
		"    return {'value': provider.VALUE}\n";
	neurus::ScriptEngine engine;
	ASSERT_TRUE(engine.Initialize());
	auto provider = Request(files);
	provider.nameSpace = "entry_provider";
	provider.pythonRoot = providerRoot.string();
	ASSERT_TRUE(engine.InvokeEntry(provider).ok) << engine.LastRunMessage();
	auto consumer = Request(files);
	consumer.nameSpace = "entry_consumer";
	consumer.pythonRoot = files.python.string();
	std::ofstream(files.python / "cross.py") <<
		"from neurus_plugins.entry_provider import VALUE\n"
		"def invoke(ctx, argv):\n"
		"    return {'value': VALUE}\n";
	consumer.entry = "cross:invoke";
	consumer.providerDependencies = {{"entry_consumer", {"entry_provider"}},
		{"entry_provider", {}}};
	const auto result = engine.InvokeEntry(consumer);
	ASSERT_TRUE(result.ok) << engine.LastRunMessage();
	EXPECT_EQ(result.value["value"], 37);
	EXPECT_TRUE(engine.RunStringChecked(
		"import sys; assert 'neurus_plugins.entry_provider' in sys.modules; "
		"assert not any(p.endswith('provider/res/python') for p in sys.path)"));
	engine.Shutdown();
}

TEST(PluginEntry, HostDeclaredTestsShareProviderPackageWithInvocations)
{
	PluginFiles files;
	const auto tests = files.root / "tests";
	std::filesystem::create_directories(tests);
	std::ofstream(tests / "test_provider.py") <<
		"import unittest\n"
		"from neurus_plugins.entry_test import VALUE\n"
		"class ProviderTest(unittest.TestCase):\n"
		"    def test_named_package(self):\n"
		"        self.assertEqual(VALUE, 17)\n";
	neurus::ScriptEngine engine;
	ASSERT_TRUE(engine.Initialize());
	const auto run = engine.RunPluginTests({"entry_test", files.python.string(), tests.string(), "test_*.py"});
	ASSERT_TRUE(run.ok) << engine.LastRunMessage();
	EXPECT_EQ(run.value["tests"], 1);
	EXPECT_EQ(run.value["failures"], 0);
	EXPECT_EQ(run.value["errors"], 0);
	// The same named suite also succeeds through direct unittest invocation,
	// independently of the host's RunPluginTests result aggregation.
	ASSERT_TRUE(engine.RunStringChecked(
		"import unittest; "
		"suite = unittest.defaultTestLoader.loadTestsFromName("
		"'neurus_plugins.entry_test.__tests__.test_provider'); "
		"report = unittest.TestResult(); suite.run(report); "
		"assert report.testsRun == 1 and report.wasSuccessful()")) << engine.LastRunMessage();
	EXPECT_EQ(engine.InvokeEntry(Request(files)).value["value"], 17);
	engine.Shutdown();
}

TEST(PluginEntry, HostTestsCanImportOwnRelativeModule)
{
	PluginFiles files;
	const auto tests = files.root / "relative_tests";
	std::filesystem::create_directories(tests);
	std::ofstream(tests / "helper.py") << "VALUE = 53\n";
	std::ofstream(tests / "test_relative.py") <<
		"import unittest\nfrom .helper import VALUE\n"
		"class Relative(unittest.TestCase):\n"
		"    def test_own_package(self): self.assertEqual(VALUE, 53)\n";
	neurus::ScriptEngine engine;
	ASSERT_TRUE(engine.Initialize());
	const auto run = engine.RunPluginTests({"relative_host", files.python.string(), tests.string(), "test_*.py"});
	ASSERT_TRUE(run.ok) << engine.LastRunMessage();
	EXPECT_EQ(run.value.at("tests"), 1);
	engine.Shutdown();
}

TEST(PluginEntry, NonAsciiPythonRootLoadsOwnInitializerAndEntry)
{
	PluginFiles files;
	const auto python = files.root / "色彩" / "脚本";
	std::filesystem::create_directories(python);
	std::ofstream(python / "__init__.py") << "VALUE = 59\n";
	std::ofstream(python / "tools.py") <<
		"from . import VALUE\n"
		"def invoke(ctx, argv): return {'value': VALUE}\n";
	auto request = Request(files);
	request.nameSpace = "unicode_root";
	const auto bytes = python.u8string();
	request.pythonRoot = std::string(bytes.begin(), bytes.end());
	neurus::ScriptEngine engine;
	ASSERT_TRUE(engine.Initialize());
	const auto result = engine.InvokeEntry(request);
	ASSERT_TRUE(result.ok) << engine.LastRunMessage() << " python_root=" << request.pythonRoot;
	EXPECT_EQ(result.value.at("value"), 59);
	engine.Shutdown();
}

TEST(PluginEntry, UnitModeIsNotDispatchedThroughEmbeddedHostTestCommand)
{
	namespace fs = std::filesystem;
	const auto root = fs::temp_directory_path() /
		("neurus_unit_dispatch_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
	struct Cleanup { fs::path path; ~Cleanup() { std::error_code ignored; fs::remove_all(path, ignored); } } cleanup{root};
	const auto store = root / "store";
	const auto package = store / "unit_case" / "versions" / "1.0.0" / std::string(64, 'a');
	fs::create_directories(package / "tests");
	struct RestoreEnvironment
	{
		std::string pluginRoot = neurus::EnvironmentValue("NEURUS_PLUGIN_ROOT");
		std::string validation = neurus::EnvironmentValue("NEURUS_PLUGIN_VALIDATION_ENV");
		~RestoreEnvironment()
		{
			neurus::SetEnvironmentValue("NEURUS_PLUGIN_ROOT", pluginRoot.empty() ? nullptr : pluginRoot.c_str());
			neurus::SetEnvironmentValue("NEURUS_PLUGIN_VALIDATION_ENV", validation.empty() ? nullptr : validation.c_str());
		}
	} restoreEnvironment;
	const auto stage = root / "staged-venv";
	CreateStagedVenv(stage);
	ASSERT_TRUE(neurus::SetEnvironmentValue("NEURUS_PLUGIN_ROOT", store.string().c_str()));
	ASSERT_TRUE(neurus::SetEnvironmentValue("NEURUS_PLUGIN_VALIDATION_ENV", stage.string().c_str()));
	const auto marker = package / "unit-marker.txt";
	std::ofstream(package / "tests" / "test_dispatch.py") <<
		"import unittest, os, pathlib, sys, json, neurus_staged_probe\nclass Dispatch(unittest.TestCase):\n"
		"    def test_child_unit(self):\n"
		"        pathlib.Path(" << nlohmann::json(marker.string()).dump() <<
		").write_text(json.dumps({'pid': os.getpid(), 'prefix': sys.prefix, "
		"'executable': sys.executable, 'version': neurus_staged_probe.VERSION, "
		"'module': neurus_staged_probe.__file__}))\n";
	const nlohmann::json manifest = {
		{"name", "unit-case"}, {"namespace", "unit_case"}, {"version", "1.0.0"},
		{"display_name", "Unit Case"}, {"manifest_digest", std::string(64, 'a')},
		{"python_root", "res/python"}, {"dependencies", nlohmann::json::array()},
		{"provider_dependencies", nlohmann::json::object()},
		{"contributions", nlohmann::json::array()}, {"libraries", nlohmann::json::array()},
		{"exports", nlohmann::json::array()},
		{"tests", {{"path", "tests"}, {"pattern", "test_*.py"},
		           {"runner", "unittest"}, {"mode", "unit"}}}
	};
	std::ofstream(package / "manifest.json") << manifest.dump();
	std::ofstream(store / "registry.json") << nlohmann::json{
		{"schema_version", 1}, {"generation", 1},
		{"plugins", {{"unit_case", {{"manifest", manifest}, {"generation", 1},
		                              {"enabled", true}}}}}
	}.dump();
	neurus::ApplicationCore app;
	app.InitializePlugins(neurus::plugin::PluginPaths{store,
		neurus::plugin::DefaultPluginPaths().pythonExecutable, {}, stage, {}});
	neurus::Editor editor(nullptr, app.RenderDefaults());
	const auto info = app.ExecutePluginCommand({neurus::command::kPluginInfo,
		{{"namespace", "unit_case"}}}, editor);
	ASSERT_TRUE(info.ok) << info.message;
	EXPECT_EQ(info.details.at("namespace"), "unit_case");
	EXPECT_TRUE(info.details.at("enabled").get<bool>());
	ASSERT_FALSE(fs::exists(marker));
	ASSERT_TRUE(app.Script().Initialize());
	const auto site = app.Script().EvalStringChecked(
		"__import__('sysconfig').get_path('purelib', vars={'base': __import__('sys').prefix, 'platbase': __import__('sys').prefix})");
	ASSERT_TRUE(site) << app.Script().LastRunMessage();
	ASSERT_GE(site->size(), 2u);
	const auto sitePath = fs::path(site->substr(1, site->size() - 2));
	fs::create_directories(sitePath);
	std::ofstream(sitePath / "neurus_staged_probe.py") << "VERSION = 'unit-staged'\n";
	const auto result = app.ExecutePluginCommand({neurus::command::kPluginTest,
		{{"namespace", "unit_case"}}}, editor);
	ASSERT_TRUE(result.ok) << result.message << ' ' << result.details.dump();
	EXPECT_EQ(result.details.at("result").at("tests"), 1);
	ASSERT_TRUE(fs::is_regular_file(marker));
	const auto provenance = nlohmann::json::parse(std::ifstream(marker));
	EXPECT_GT(provenance.at("pid").get<int>(), 0);
	EXPECT_NE(provenance.at("pid").get<int>(), neurus::CurrentProcessId());
	EXPECT_EQ(fs::weakly_canonical(fs::path(provenance.at("prefix").get<std::string>())),
		fs::weakly_canonical(stage)) << provenance.dump();
	// Resolve directory aliases, but not the venv's launcher symlink to base Python.
	const fs::path launcher(provenance.at("executable").get<std::string>());
	EXPECT_TRUE(IsWithin(fs::canonical(launcher.parent_path()) / launcher.filename(),
		fs::canonical(stage))) << provenance.dump();
	EXPECT_EQ(provenance.at("version"), "unit-staged");
	EXPECT_TRUE(IsWithin(fs::weakly_canonical(fs::path(provenance.at("module").get<std::string>())),
		fs::weakly_canonical(sitePath))) << provenance.dump();
	EXPECT_TRUE(app.Script().RunStringChecked(
		"import sys; assert 'neurus_plugins.unit_case' not in sys.modules"));
	app.Script().Shutdown();
}

TEST(PluginEntry, CatalogConsumerColdImportsDeclaredProviderBeforeInvocation)
{
	namespace fs = std::filesystem;
	const auto root = fs::temp_directory_path() /
		("neurus_cold_provider_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
	struct Cleanup { fs::path path; ~Cleanup() { std::error_code ignored; fs::remove_all(path, ignored); } } cleanup{root};
	const auto store = root / "store";
	const auto providerRoot = store / "common" / "versions" / "1.5.0" / std::string(64, 'b');
	const auto consumerRoot = store / "alpha" / "versions" / "1.0.0" / std::string(64, 'a');
	fs::create_directories(providerRoot / "res/python");
	fs::create_directories(consumerRoot / "res/python");
	std::ofstream(providerRoot / "res/python/__init__.py") << "VALUE = 37\n";
	std::ofstream(consumerRoot / "res/python/tools.py") <<
		"from neurus_plugins.common import VALUE\n"
		"def invoke(ctx, argv):\n"
		"    return {'provider_value': VALUE}\n";
	const nlohmann::json common = {
		{"name", "common"}, {"namespace", "common"}, {"version", "1.5.0"},
		{"display_name", "Common"}, {"manifest_digest", std::string(64, 'b')},
		{"python_root", "res/python"}, {"dependencies", nlohmann::json::array()},
		{"provider_dependencies", nlohmann::json::object()},
		{"contributions", nlohmann::json::array()}, {"libraries", nlohmann::json::array()},
		{"exports", nlohmann::json::array()}
	};
	const nlohmann::json alpha = {
		{"name", "alpha"}, {"namespace", "alpha"}, {"version", "1.0.0"},
		{"display_name", "Alpha"}, {"manifest_digest", std::string(64, 'a')},
		{"python_root", "res/python"}, {"dependencies", nlohmann::json::array()},
		{"provider_dependencies", {{"common", ">=1.2,<2"}}},
		{"contributions", nlohmann::json::array({
			{{"kind", "command"}, {"id", "invoke"}, {"entry", "tools:invoke"}}})},
		{"libraries", nlohmann::json::array()}, {"exports", nlohmann::json::array()}
	};
	std::ofstream(providerRoot / "manifest.json") << common.dump();
	std::ofstream(consumerRoot / "manifest.json") << alpha.dump();
	std::ofstream(store / "registry.json") << nlohmann::json{
		{"schema_version", 1}, {"generation", 1},
		{"plugins", {
			{"alpha", {{"manifest", alpha}, {"generation", 1}, {"enabled", true}}},
			{"common", {{"manifest", common}, {"generation", 1}, {"enabled", true}}}
		}}
	}.dump();
	neurus::ApplicationCore app;
	app.InitializePlugins(neurus::plugin::PluginPaths{store, {}, {}, root / "environment", {}});
	neurus::Editor editor(nullptr, app.RenderDefaults());
	editor.Initialize();
	editor.NewScene();
	ASSERT_TRUE(app.Script().Initialize());
	app.Script().SetEventQueue(&editor.GetEventQueue());
	ASSERT_TRUE(app.Script().RunStringChecked(
		"import sys; assert 'neurus_plugins.common' not in sys.modules"));
	const auto response = app.ExecutePluginCommand({neurus::command::kPluginInvoke,
		{{"namespace", "alpha"}, {"command", "invoke"}, {"argv", nlohmann::json::array()}}}, editor);
	ASSERT_TRUE(response.ok) << response.message;
	EXPECT_EQ(response.details.at("result").at("provider_value"), 37);
	EXPECT_TRUE(app.Script().RunStringChecked(
		"import sys; modules = list(sys.modules); "
		"assert modules.index('neurus_plugins.common') < modules.index('neurus_plugins.alpha')"))
		<< app.Script().LastRunMessage();
	app.Script().Shutdown();
}

TEST(PluginEntry, TransitiveProviderImportDoesNotAuthorizeConsumerDirectImport)
{
	namespace fs = std::filesystem;
	const auto root = fs::temp_directory_path() /
		("neurus_transitive_import_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
	struct Cleanup { fs::path path; ~Cleanup() { std::error_code ignored; fs::remove_all(path, ignored); } } cleanup{root};
	const auto store = root / "store";
	const auto package = [&](const std::string& name, char digest) {
		const auto path = store / name / "versions" / "1.0.0" / std::string(64, digest);
		fs::create_directories(path / "res/python");
		return path;
	};
	const auto cRoot = package("trans_c", 'c');
	const auto bRoot = package("trans_b", 'b');
	const auto aRoot = package("trans_a", 'a');
	std::ofstream(cRoot / "res/python/__init__.py") << "VALUE = 73\n";
	std::ofstream(bRoot / "res/python/__init__.py") <<
		"from neurus_plugins.trans_c import VALUE\n";
	std::ofstream(aRoot / "res/python/tools.py") <<
		"import importlib\n"
		"def via_b(ctx, argv):\n"
		"    from neurus_plugins.trans_b import VALUE\n"
		"    return {'value': VALUE}\n"
		"def directly_c(ctx, argv):\n"
		"    from neurus_plugins.trans_c import VALUE\n"
		"    return {'value': VALUE}\n"
		"def dynamic_c(ctx, argv):\n"
		"    return {'value': importlib.import_module('neurus_plugins.trans_c').VALUE}\n";
	const auto manifest = [](const std::string& name, char digest, nlohmann::json dependencies,
	                         nlohmann::json contributions) {
		return nlohmann::json{{"name", name}, {"namespace", name}, {"version", "1.0.0"},
			{"display_name", name}, {"manifest_digest", std::string(64, digest)},
			{"python_root", "res/python"}, {"dependencies", nlohmann::json::array()},
			{"provider_dependencies", std::move(dependencies)}, {"contributions", std::move(contributions)},
			{"libraries", nlohmann::json::array()}, {"exports", nlohmann::json::array()}};
	};
	const auto c = manifest("trans_c", 'c', nlohmann::json::object(), nlohmann::json::array());
	const auto b = manifest("trans_b", 'b', {{"trans_c", ">=1,<2"}}, nlohmann::json::array());
	const auto a = manifest("trans_a", 'a', {{"trans_b", ">=1,<2"}}, nlohmann::json::array({
		{{"kind", "command"}, {"id", "via_b"}, {"entry", "tools:via_b"}},
		{{"kind", "command"}, {"id", "directly_c"}, {"entry", "tools:directly_c"}},
		{{"kind", "command"}, {"id", "dynamic_c"}, {"entry", "tools:dynamic_c"}}}));
	std::ofstream(cRoot / "manifest.json") << c.dump();
	std::ofstream(bRoot / "manifest.json") << b.dump();
	std::ofstream(aRoot / "manifest.json") << a.dump();
	std::ofstream(store / "registry.json") << nlohmann::json{{"schema_version", 1}, {"generation", 1},
		{"plugins", {{"trans_a", {{"manifest", a}, {"generation", 1}, {"enabled", true}}},
		             {"trans_b", {{"manifest", b}, {"generation", 1}, {"enabled", true}}},
		             {"trans_c", {{"manifest", c}, {"generation", 1}, {"enabled", true}}}}}}.dump();
	neurus::ApplicationCore app;
	app.InitializePlugins(neurus::plugin::PluginPaths{store, {}, {}, root / "environment", {}});
	neurus::Editor editor(nullptr, app.RenderDefaults());
	editor.Initialize();
	editor.NewScene();
	ASSERT_TRUE(app.Script().Initialize());
	app.Script().SetEventQueue(&editor.GetEventQueue());
	const auto invoke = [&](const char* id) {
		return app.ExecutePluginCommand({neurus::command::kPluginInvoke,
			{{"namespace", "trans_a"}, {"command", id}, {"argv", nlohmann::json::array()}}}, editor);
	};
	const auto allowed = invoke("via_b");
	ASSERT_TRUE(allowed.ok) << allowed.message << ' ' << allowed.details.dump();
	EXPECT_EQ(allowed.details.at("result").at("value"), 73);
	const auto denied = invoke("directly_c");
	EXPECT_FALSE(denied.ok) << "A may use B, and B may import C, but A cannot import C directly";
	const auto dynamic = invoke("dynamic_c");
	EXPECT_FALSE(dynamic.ok) << "importlib.import_module must enforce A's direct provider edges";
	app.Script().Shutdown();
}

TEST(PluginEntry, UnitChildRejectsDynamicTransitiveImportButAllowsDeclaredProviderChain)
{
	LifecycleFiles files;
	using Json = LifecycleFiles::Json;
	const auto stage = files.root / "staged-venv";
	CreateStagedVenv(stage);
	const auto c = LifecycleFiles::Manifest("unit_c", 'c', Json::object(), Json::array());
	const auto b = LifecycleFiles::Manifest("unit_b", 'b', {{"unit_c", ">=1,<2"}}, Json::array());
	Json a = LifecycleFiles::Manifest("unit_a", 'a', {{"unit_b", ">=1,<2"}}, Json::array());
	a["tests"] = {{"path", "tests"}, {"pattern", "test_*.py"},
		{"runner", "unittest"}, {"mode", "unit"}};
	const auto package = [&](const Json& manifest) {
		return files.store / manifest.at("namespace").get<std::string>() / "versions" /
			manifest.at("version").get<std::string>() / manifest.at("manifest_digest").get<std::string>();
	};
	LifecycleFiles::Write(package(c) / "res/python/__init__.py", "VALUE = 31\n");
	LifecycleFiles::Write(package(b) / "res/python/__init__.py",
		"from neurus_plugins.unit_c import VALUE\n");
	LifecycleFiles::Write(package(a) / "res/python/tools.py",
		"import importlib\n"
		"def via_b():\n"
		"    from neurus_plugins.unit_b import VALUE\n"
		"    return VALUE\n"
		"def dynamic_c():\n"
		"    return importlib.import_module('neurus_plugins.unit_c').VALUE\n");
	LifecycleFiles::Write(package(a) / "tests/test_edges.py",
		"import unittest\n"
		"from neurus_plugins.unit_a import tools\n"
		"class Edges(unittest.TestCase):\n"
		"    def test_declared_chain_and_undeclared_dynamic_import(self):\n"
		"        self.assertEqual(tools.via_b(), 31)\n"
		"        with self.assertRaisesRegex(ImportError, 'not declared'):\n"
		"            tools.dynamic_c()\n");
	for (const auto& manifest : {a, b, c})
		LifecycleFiles::Write(package(manifest) / "manifest.json", manifest.dump());
	LifecycleFiles::Write(files.store / "registry.json", Json{{"schema_version", 1}, {"generation", 1},
		{"plugins", {{"unit_a", {{"manifest", a}, {"generation", 1}, {"enabled", true}}},
		             {"unit_b", {{"manifest", b}, {"generation", 1}, {"enabled", true}}},
		             {"unit_c", {{"manifest", c}, {"generation", 1}, {"enabled", true}}}}}}.dump());
	neurus::ApplicationCore app;
	app.InitializePlugins(neurus::plugin::PluginPaths{files.store,
		neurus::plugin::DefaultPluginPaths().pythonExecutable, {}, stage, {}});
	neurus::Editor editor(nullptr, app.RenderDefaults());
	editor.Initialize();
	editor.NewScene();
	const auto result = app.ExecutePluginCommand({neurus::command::kPluginTest,
		{{"namespace", "unit_a"}}}, editor);
	ASSERT_TRUE(result.ok) << result.message << ' ' << result.details.dump();
	EXPECT_EQ(result.details.at("result").at("tests"), 1);
}

TEST(PluginEntry, UnitChildDiscoveredChecksCannotImportTransitiveProviderDirectly)
{
	LifecycleFiles files;
	using Json = LifecycleFiles::Json;
	const auto stage = files.root / "staged-venv";
	CreateStagedVenv(stage);
	const auto c = LifecycleFiles::Manifest("check_c", 'c', Json::object(), Json::array());
	const auto b = LifecycleFiles::Manifest("check_b", 'b', {{"check_c", ">=1,<2"}}, Json::array());
	Json a = LifecycleFiles::Manifest("check_a", 'a', {{"check_b", ">=1,<2"}}, Json::array());
	a["tests"] = {{"path", "checks"}, {"pattern", "check_*.py"},
		{"runner", "unittest"}, {"mode", "unit"}};
	LifecycleFiles::Write(files.Package(c) / "res/python/__init__.py", "VALUE = 47\n");
	LifecycleFiles::Write(files.Package(b) / "res/python/__init__.py",
		"import importlib\n"
		"def read_c(): return importlib.import_module('neurus_plugins.check_c').VALUE\n");
	LifecycleFiles::Write(files.Package(a) / "checks/__init__.py", "");
	LifecycleFiles::Write(files.Package(a) / "checks/check_edges.py",
		"import importlib, unittest\n"
		"class Edges(unittest.TestCase):\n"
		"    def test_check_owner_and_declared_b_to_c(self):\n"
		"        from neurus_plugins.check_b import read_c\n"
		"        self.assertEqual(read_c(), 47)\n"
		"        with self.assertRaisesRegex(ImportError, 'not declared'):\n"
		"            importlib.import_module('neurus_plugins.check_c')\n");
	LifecycleFiles::Write(files.Package(a) / "checks/nested/__init__.py", "");
	LifecycleFiles::Write(files.Package(a) / "checks/nested/check_nested.py",
		"import importlib, unittest\n"
		"class Nested(unittest.TestCase):\n"
		"    def test_nested_check_owner(self):\n"
		"        with self.assertRaisesRegex(ImportError, 'not declared'):\n"
		"            importlib.import_module('neurus_plugins.check_c')\n");
	for (const auto& manifest : {a, b, c})
		LifecycleFiles::Write(files.Package(manifest) / "manifest.json", manifest.dump());
	LifecycleFiles::Write(files.store / "registry.json", Json{{"schema_version", 1}, {"generation", 1},
		{"plugins", {{"check_a", {{"manifest", a}, {"generation", 1}, {"enabled", true}}},
		             {"check_b", {{"manifest", b}, {"generation", 1}, {"enabled", true}}},
		             {"check_c", {{"manifest", c}, {"generation", 1}, {"enabled", true}}}}}}.dump());
	neurus::ApplicationCore app;
	app.InitializePlugins(neurus::plugin::PluginPaths{files.store,
		neurus::plugin::DefaultPluginPaths().pythonExecutable, {}, stage, {}});
	neurus::Editor editor(nullptr, app.RenderDefaults());
	editor.Initialize();
	editor.NewScene();
	const auto result = app.ExecutePluginCommand({neurus::command::kPluginTest,
		{{"namespace", "check_a"}}}, editor);
	ASSERT_TRUE(result.ok) << result.message << ' ' << result.details.dump();
	EXPECT_EQ(result.details.at("result").at("tests"), 2) << result.details.dump();
}

TEST(PluginEntry, StagedValidationEnvironmentReplacesSharedSitePackages)
{
	namespace fs = std::filesystem;
	const auto root = fs::temp_directory_path() /
		("neurus_staged_script_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
	struct Cleanup { fs::path path; ~Cleanup() { std::error_code ignored; fs::remove_all(path, ignored); } } cleanup{root};
	struct RestoreEnvironment
	{
		std::string pluginRoot = neurus::EnvironmentValue("NEURUS_PLUGIN_ROOT");
		std::string validation = neurus::EnvironmentValue("NEURUS_PLUGIN_VALIDATION_ENV");
		~RestoreEnvironment()
		{
			neurus::SetEnvironmentValue("NEURUS_PLUGIN_ROOT", pluginRoot.empty() ? nullptr : pluginRoot.c_str());
			neurus::SetEnvironmentValue("NEURUS_PLUGIN_VALIDATION_ENV", validation.empty() ? nullptr : validation.c_str());
		}
	} restore;
	const auto stage = root / "staged-venv";
	const auto shared = root / "shared-venv";
	CreateStagedVenv(stage);
	fs::create_directories(shared);
	ASSERT_TRUE(neurus::SetEnvironmentValue("NEURUS_PLUGIN_ROOT", (root / "store").string().c_str()));
	ASSERT_TRUE(neurus::SetEnvironmentValue("NEURUS_PLUGIN_VALIDATION_ENV", stage.string().c_str()));
	neurus::ScriptEngine engine;
	ASSERT_TRUE(engine.Initialize(shared.string()));
	EXPECT_EQ(engine.EnvironmentPath(), stage.string());
	const auto site = engine.EvalStringChecked(
		"__import__('sysconfig').get_path('purelib', vars={'base': __import__('sys').prefix, 'platbase': __import__('sys').prefix})");
	ASSERT_TRUE(site) << engine.LastRunMessage();
	ASSERT_GE(site->size(), 2u);
	const auto sitePath = fs::path(site->substr(1, site->size() - 2));
	ASSERT_TRUE(sitePath.is_absolute());
	fs::create_directories(sitePath);
	std::ofstream(sitePath / "neurus_staged_probe.py") << "VERSION = 'staged-only'\n";
	const auto provenance = engine.EvalStringChecked(
		"{'prefix': __import__('sys').prefix, "
		"'executable': __import__('sys').executable, "
		"'module': __import__('neurus_staged_probe').__file__, "
		"'version': __import__('neurus_staged_probe').VERSION}");
	ASSERT_TRUE(provenance) << engine.LastRunMessage()
		<< " staged=" << stage << " site=" << sitePath;
	const auto normalized = engine.EvalStringChecked(
		"(__import__('pathlib').Path(__import__('sys').prefix).resolve() == "
		"__import__('pathlib').Path(" + nlohmann::json(stage.string()).dump() + ").resolve() and "
		"__import__('pathlib').Path(__import__('sys').executable).absolute().is_relative_to("
		"__import__('pathlib').Path(" + nlohmann::json(stage.string()).dump() + ").absolute()) and "
		"__import__('pathlib').Path(__import__('neurus_staged_probe').__file__).resolve().is_relative_to("
		"__import__('pathlib').Path(" + nlohmann::json(sitePath.string()).dump() + ").resolve()) and "
		"__import__('neurus_staged_probe').VERSION == 'staged-only')");
	ASSERT_TRUE(normalized) << engine.LastRunMessage() << " provenance=" << *provenance
		<< " staged=" << stage << " site=" << sitePath;
	EXPECT_EQ(*normalized, "True") << " provenance=" << *provenance
		<< " staged=" << stage << " site=" << sitePath;
	engine.Shutdown();
}

TEST(PluginEntry, InvalidStagedVenvProvenanceFailsClosed)
{
	namespace fs = std::filesystem;
	const auto root = fs::temp_directory_path() /
		("neurus_invalid_staged_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
	struct Cleanup { fs::path path; ~Cleanup() { std::error_code ignored; fs::remove_all(path, ignored); } } cleanup{root};
	struct RestoreEnvironment
	{
		std::string pluginRoot = neurus::EnvironmentValue("NEURUS_PLUGIN_ROOT");
		std::string validation = neurus::EnvironmentValue("NEURUS_PLUGIN_VALIDATION_ENV");
		~RestoreEnvironment()
		{
			neurus::SetEnvironmentValue("NEURUS_PLUGIN_ROOT", pluginRoot.empty() ? nullptr : pluginRoot.c_str());
			neurus::SetEnvironmentValue("NEURUS_PLUGIN_VALIDATION_ENV", validation.empty() ? nullptr : validation.c_str());
		}
	} restore;
	const auto invalid = root / "not-a-venv";
	fs::create_directories(invalid);
	ASSERT_TRUE(neurus::SetEnvironmentValue("NEURUS_PLUGIN_ROOT", root.string().c_str()));
	ASSERT_TRUE(neurus::SetEnvironmentValue("NEURUS_PLUGIN_VALIDATION_ENV", invalid.string().c_str()));
	{
		neurus::ScriptEngine engine;
		EXPECT_FALSE(engine.Initialize()) << "Invalid staging must not silently attach the shared Python environment";
		EXPECT_FALSE(engine.IsReady());
	}
	CreateStagedVenv(invalid);
	// The launcher exists, but a forged prefix must not silently become the shared interpreter.
	const auto config = invalid / "pyvenv.cfg";
	fs::remove(config);
	{
		neurus::ScriptEngine engine;
		EXPECT_FALSE(engine.Initialize()) << "A Python executable without venv provenance is not a staged host";
		EXPECT_FALSE(engine.IsReady());
	}
}

TEST(PluginEntry, HostTestsImportModuleFromSameStagedSiteAsUnitChild)
{
	namespace fs = std::filesystem;
	const auto root = fs::temp_directory_path() /
		("neurus_staged_host_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
	struct Cleanup { fs::path path; ~Cleanup() { std::error_code ignored; fs::remove_all(path, ignored); } } cleanup{root};
	struct RestoreEnvironment
	{
		std::string pluginRoot = neurus::EnvironmentValue("NEURUS_PLUGIN_ROOT");
		std::string validation = neurus::EnvironmentValue("NEURUS_PLUGIN_VALIDATION_ENV");
		~RestoreEnvironment()
		{
			neurus::SetEnvironmentValue("NEURUS_PLUGIN_ROOT", pluginRoot.empty() ? nullptr : pluginRoot.c_str());
			neurus::SetEnvironmentValue("NEURUS_PLUGIN_VALIDATION_ENV", validation.empty() ? nullptr : validation.c_str());
		}
	} restore;
	const auto stage = root / "staged-venv";
	const auto store = root / "store";
	const auto package = store / "host_case" / "versions" / "1.0.0" / std::string(64, 'd');
	CreateStagedVenv(stage);
	fs::create_directories(package / "tests");
	std::ofstream(package / "tests/helper.py") << "VALUE = 61\n";
	const nlohmann::json manifest = {
		{"name", "host-case"}, {"namespace", "host_case"}, {"version", "1.0.0"},
		{"display_name", "Host Case"}, {"manifest_digest", std::string(64, 'd')},
		{"python_root", "res/python"}, {"dependencies", nlohmann::json::array()},
		{"provider_dependencies", nlohmann::json::object()},
		{"contributions", nlohmann::json::array()}, {"libraries", nlohmann::json::array()},
		{"exports", nlohmann::json::array()},
		{"tests", {{"path", "tests"}, {"pattern", "test_*.py"},
		           {"runner", "unittest"}, {"mode", "host"}}}
	};
	std::ofstream(package / "manifest.json") << manifest.dump();
	std::ofstream(store / "registry.json") << nlohmann::json{
		{"schema_version", 1}, {"generation", 1},
		{"plugins", {{"host_case", {{"manifest", manifest}, {"generation", 1}, {"enabled", true}}}}}
	}.dump();
	ASSERT_TRUE(neurus::SetEnvironmentValue("NEURUS_PLUGIN_ROOT", store.string().c_str()));
	ASSERT_TRUE(neurus::SetEnvironmentValue("NEURUS_PLUGIN_VALIDATION_ENV", stage.string().c_str()));
	neurus::ApplicationCore app;
	app.InitializePlugins(neurus::plugin::PluginPaths{store,
		neurus::plugin::DefaultPluginPaths().pythonExecutable, {}, stage, {}});
	neurus::Editor editor(nullptr, app.RenderDefaults());
	editor.Initialize();
	editor.NewScene();
	ASSERT_TRUE(app.Script().Initialize());
	app.Script().SetEventQueue(&editor.GetEventQueue());
	const auto site = app.Script().EvalStringChecked(
		"__import__('sysconfig').get_path('purelib', vars={'base': __import__('sys').prefix, 'platbase': __import__('sys').prefix})");
	ASSERT_TRUE(site) << app.Script().LastRunMessage();
	ASSERT_GE(site->size(), 2u);
	const auto sitePath = fs::path(site->substr(1, site->size() - 2));
	fs::create_directories(sitePath);
	std::ofstream(sitePath / "neurus_staged_probe.py") << "VERSION = 'host-staged'\n";
	std::ofstream(package / "tests/test_provenance.py") <<
		"import pathlib, sys, unittest, neurus_staged_probe\n"
		"from .helper import VALUE\n"
		"class Provenance(unittest.TestCase):\n"
		"    def test_staged_site(self):\n"
		"        self.assertEqual(VALUE, 61)\n"
		"        self.assertEqual(neurus_staged_probe.VERSION, 'host-staged')\n"
		"        prefix = pathlib.Path(sys.prefix).resolve()\n"
		"        module = pathlib.Path(neurus_staged_probe.__file__).resolve()\n"
		"        executable = pathlib.Path(sys.executable).absolute()\n"
		"        self.assertTrue(module.is_relative_to(prefix), "
		"f'prefix={prefix}, module={module}, executable={executable}')\n"
		"        self.assertTrue(executable.parent.resolve().is_relative_to(prefix), "
		"f'prefix={prefix}, module={module}, executable={executable}')\n";
	std::ofstream(package / "tests/test_provenance.py", std::ios::app) <<
		"        self.assertTrue(module.is_relative_to(pathlib.Path(" <<
		nlohmann::json(sitePath.string()).dump() <<
		").resolve()), f'prefix={prefix}, module={module}, executable={executable}')\n";
	const auto result = app.ExecutePluginCommand({neurus::command::kPluginTest,
		{{"namespace", "host_case"}}}, editor);
	ASSERT_TRUE(result.ok) << result.message << ' ' << result.details.dump();
	EXPECT_EQ(result.details.at("result").at("tests"), 1);
	EXPECT_EQ(result.details.at("result").at("failures"), 0);
	app.Script().Shutdown();
}

TEST(PluginLifecycleTest, ImportedModuleOnlyProviderRevisionRequiresAnotherRestart)
{
	LifecycleFiles files;
	using Json = LifecycleFiles::Json;
	const auto consumer = LifecycleFiles::Manifest("lifecycle_consumer", 'c',
		{{"lifecycle_provider", ">=1,<2"}}, Json::array({
			{{"kind", "command"}, {"id", "read"}, {"entry", "tools:read"}}}));
	LifecycleFiles::Write(files.Package(consumer) / "res/python/tools.py",
		"from neurus_plugins.lifecycle_provider import VALUE\n"
		"def read(ctx, argv): return {'value': VALUE}\n");
	LifecycleFiles::Write(files.Package(consumer) / "manifest.json", consumer.dump());
	const auto first = files.Revision('a', 17);
	files.Publish(first, &consumer, 1);
	neurus::ApplicationCore app;
	app.InitializePlugins(neurus::plugin::PluginPaths{files.store, {}, {}, files.root / "env", {}});
	auto* manager = app.Plugins();
	ASSERT_NE(manager, nullptr);
	ASSERT_TRUE(manager->Info("lifecycle_provider"));
	ASSERT_TRUE(manager->Info("lifecycle_provider")->activeEnabled);
	ASSERT_TRUE(manager->Info("lifecycle_consumer")->activeEnabled);
	EXPECT_TRUE(manager->Info("lifecycle_provider")->contributions.empty())
		<< "Provider exists for its Python package, not a menu or command contribution";
	neurus::Editor editor(nullptr, app.RenderDefaults());
	editor.Initialize();
	editor.NewScene();
	ASSERT_TRUE(app.Script().Initialize());
	app.Plugins()->SetInterpreterActive(true);
	app.Script().SetEventQueue(&editor.GetEventQueue());
	const auto invoked = app.ExecutePluginCommand({neurus::command::kPluginInvoke,
		{{"namespace", "lifecycle_consumer"}, {"command", "read"}, {"argv", Json::array()}}}, editor);
	ASSERT_TRUE(invoked.ok) << invoked.message << ' ' << invoked.details.dump();
	EXPECT_EQ(invoked.details.at("result").at("value"), 17);
	ASSERT_TRUE(app.Script().RunStringChecked(
		"import sys; assert 'neurus_plugins.lifecycle_provider' in sys.modules"));
	const auto updated = files.Revision('b', 19);
	files.Publish(updated, &consumer, 2);
	manager->Refresh();
	const auto provider = manager->Info("lifecycle_provider");
	const auto dependent = manager->Info("lifecycle_consumer");
	ASSERT_TRUE(provider);
	ASSERT_TRUE(dependent);
	EXPECT_TRUE(provider->pendingRestart)
		<< "A package imported transitively during the active interpreter cannot switch revisions";
	EXPECT_FALSE(provider->activeEnabled);
	EXPECT_FALSE(dependent->activeEnabled);
	EXPECT_FALSE(manager->Find("lifecycle_consumer", neurus::plugin::ContributionKind::Command, "read"));
	app.Script().Shutdown();
	neurus::plugin::PluginManager restarted({files.store, {}, {}, files.root / "env", {}});
	ASSERT_TRUE(restarted.Info("lifecycle_provider"));
	EXPECT_TRUE(restarted.Info("lifecycle_provider")->activeEnabled);
	EXPECT_TRUE(restarted.Info("lifecycle_consumer")->activeEnabled);
}

TEST(PluginLifecycleTest, StagedValidationChecksOrdinaryLibraryMetadataWhileListingStaysLazy)
{
	LifecycleFiles files;
	using Json = LifecycleFiles::Json;
	auto manifest = LifecycleFiles::Manifest("lifecycle_provider", 'a', Json::object(), Json::array());
	manifest["libraries"] = Json::array({{{"source", "assets/tint.neurus.json"}}});
	manifest["exports"] = Json::array({{{"id", "lifecycle_provider:tint_shader"}, {"uid", 1},
		{"type", "neurus::ComputeShader"}, {"source", "assets/tint.neurus.json"}}});
	const auto fixture = std::filesystem::path(__FILE__).parent_path().parent_path() /
		"fixtures/plugin_templates/passes/tint.neurus.json";
	std::ifstream input(fixture);
	ASSERT_TRUE(input.good());
	Json document = Json::parse(input);
	auto& pool = document["project"]["m_resources"];
	pool["resources_"] = Json::array({pool["resources_"][0]});
	pool["next_uid"] = 2;
	document["project"]["proj_exports"]["exports"] = Json::array({
		{{"id", "tint_shader"}, {"uid", 1}, {"type", "neurus::ComputeShader"}}});
	const auto source = files.Package(manifest) / "assets/tint.neurus.json";
	LifecycleFiles::Write(source, document.dump());
	LifecycleFiles::Write(files.Package(manifest) / "manifest.json", manifest.dump());
	files.Publish(manifest, nullptr, 1);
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
	const auto environment = files.root / "validation-env";
	ASSERT_TRUE(neurus::SetEnvironmentValue("NEURUS_PLUGIN_ROOT", files.store.string().c_str()));
	ASSERT_TRUE(neurus::SetEnvironmentValue("NEURUS_PLUGIN_VALIDATION_ENV",
		environment.string().c_str()));
	neurus::ApplicationCore app;
	app.InitializePlugins(neurus::plugin::PluginPaths{files.store, {}, {}, environment, {}});
	neurus::Editor editor(nullptr, app.RenderDefaults());
	const auto validate = [&] { return app.ExecutePluginCommand(
		{neurus::command::kPluginValidateLibraries, Json::object()}, editor); };
	EXPECT_TRUE(validate().ok);
	document["project"]["m_resources"]["resources_"][0]["data"] = Json::object();
	// A new immutable catalog snapshot must inspect ordinary metadata; no
	// resource construction is requested from the live editor.
	manifest["manifest_digest"] = std::string(64, 'b');
	LifecycleFiles::Write(files.Package(manifest) / "assets/tint.neurus.json", document.dump());
	LifecycleFiles::Write(files.Package(manifest) / "manifest.json", manifest.dump());
	files.Publish(manifest, nullptr, 2);
	EXPECT_TRUE(app.ExecutePluginCommand({neurus::command::kPluginList, Json::object()}, editor).ok);
	const auto rejected = validate();
	EXPECT_FALSE(rejected.ok);
	EXPECT_NE(rejected.message.find("lifecycle_provider/assets/tint.neurus.json"), std::string::npos);
	EXPECT_NE(rejected.message.find("UID 1 type neurus::ComputeShader"), std::string::npos);
	EXPECT_NE(rejected.message.find("invalid pooled resource payload"), std::string::npos);
}

TEST(PluginLifecycleTest, InvokedViewerKeepsLiveResourceOnlyProviderUpdate)
{
	LifecycleFiles files;
	using Json = LifecycleFiles::Json;
	Json palette = LifecycleFiles::Manifest("palette", 'a', Json::object(), Json::array());
	palette["libraries"] = Json::array({{{"source", "assets/colors.neurus.json"}}});
	palette["exports"] = Json::array({{{"id", "palette:colors"}, {"uid", 1},
		{"type", "neurus::RenderGraphNodeData"}, {"source", "assets/colors.neurus.json"}}});
	const auto library = [](int revision) {
		Json document;
		document["project"]["m_resources"] = {{"next_uid", 2}, {"resources_", Json::array({
			{{"key", 1}, {"type", "neurus::RenderGraphNodeData"},
			 {"data", {{"revision", revision}}}}})}};
		document["project"]["proj_exports"]["exports"] = Json::array({
			{{"id", "colors"}, {"uid", 1}, {"type", "neurus::RenderGraphNodeData"}}});
		return document;
	};
	const auto viewer = LifecycleFiles::Manifest("viewer", 'c',
		{{"palette", ">=1,<2"}}, Json::array({
			{{"kind", "command"}, {"id", "open"}, {"entry", "tools:open"}}}));
	LifecycleFiles::Write(files.Package(palette) / "assets/colors.neurus.json", library(1).dump());
	LifecycleFiles::Write(files.Package(palette) / "manifest.json", palette.dump());
	LifecycleFiles::Write(files.Package(viewer) / "res/python/tools.py",
		"def open(ctx, argv): return {'value': 7}\n");
	LifecycleFiles::Write(files.Package(viewer) / "manifest.json", viewer.dump());
	const auto publish = [&](int generation) {
		LifecycleFiles::Write(files.store / "registry.json", Json{{"schema_version", 1},
			{"generation", generation}, {"plugins", {
				{"palette", {{"manifest", palette}, {"generation", generation}, {"enabled", true}}},
				{"viewer", {{"manifest", viewer}, {"generation", generation}, {"enabled", true}}}}}}.dump());
	};
	publish(1);
	neurus::ApplicationCore app;
	app.InitializePlugins(neurus::plugin::PluginPaths{files.store, {}, {}, files.root / "env", {}});
	auto* manager = app.Plugins();
	ASSERT_NE(manager, nullptr);
	neurus::Editor editor(nullptr, app.RenderDefaults());
	editor.Initialize();
	editor.NewScene();
	ASSERT_TRUE(app.Script().Initialize());
	app.Script().SetEventQueue(&editor.GetEventQueue());
	const auto run = [&] {
		return app.ExecutePluginCommand({neurus::command::kPluginInvoke,
			{{"namespace", "viewer"}, {"command", "open"}, {"argv", Json::array()}}}, editor);
	};
	const auto invoked = run();
	ASSERT_TRUE(invoked.ok) << invoked.message << ' ' << invoked.details.dump();
	EXPECT_EQ(invoked.details.at("result").at("value"), 7);
	ASSERT_TRUE(app.Script().RunStringChecked(
		"import sys; assert 'neurus_plugins.viewer' in sys.modules; "
		"assert 'neurus_plugins.palette' not in sys.modules")) << app.Script().LastRunMessage();
	const auto before = manager->Snapshot();
	const auto oldPalette = manager->Info("palette");
	ASSERT_TRUE(oldPalette);
	ASSERT_EQ(oldPalette->libraries.size(), 1u);
	const auto oldDocument = oldPalette->libraries.front().document;
	ASSERT_TRUE(oldDocument);
	palette["manifest_digest"] = std::string(64, 'b');
	LifecycleFiles::Write(files.Package(palette) / "assets/colors.neurus.json", library(2).dump());
	LifecycleFiles::Write(files.Package(palette) / "manifest.json", palette.dump());
	publish(2);
	manager->Refresh();
	const auto current = manager->Info("palette");
	const auto consumer = manager->Info("viewer");
	ASSERT_TRUE(current);
	ASSERT_TRUE(consumer);
	EXPECT_TRUE(current->activeEnabled) << current->diagnostic;
	EXPECT_FALSE(current->pendingRestart);
	EXPECT_TRUE(consumer->activeEnabled) << consumer->diagnostic;
	EXPECT_FALSE(consumer->pendingRestart);
	ASSERT_EQ(current->libraries.size(), 1u);
	ASSERT_TRUE(current->libraries.front().document);
	EXPECT_EQ((*oldDocument)["project"]["m_resources"]["resources_"][0]["data"]["revision"], 1);
	EXPECT_EQ((*current->libraries.front().document)["project"]["m_resources"]["resources_"][0]["data"]["revision"], 2);
	EXPECT_EQ(before.generation, 1u);
	EXPECT_EQ(before.plugins.size(), 2u);
	const auto again = run();
	ASSERT_TRUE(again.ok) << again.message << ' ' << again.details.dump();
	EXPECT_EQ(again.details.at("result").at("value"), 7);
	app.Script().Shutdown();
}

TEST(PluginLifecycleTest, FailedInitializerRetainsMountedHelperRevision)
{
	LifecycleFiles files;
	using Json = LifecycleFiles::Json;
	Json provider = LifecycleFiles::Manifest("failing_provider", 'a', Json::object(),
		Json::array({{{"kind", "command"}, {"id", "read"}, {"entry", "tools:read"}}}));
	const auto writeRevision = [&](char digest, int value, bool fails) {
		Json manifest = provider;
		manifest["manifest_digest"] = std::string(64, digest);
		LifecycleFiles::Write(files.Package(manifest) / "res/python/helper.py",
			"VALUE = " + std::to_string(value) + "\n");
		LifecycleFiles::Write(files.Package(manifest) / "res/python/__init__.py",
			"from . import helper\n" + std::string(fails ? "raise RuntimeError('initializer failed')\n" : ""));
		LifecycleFiles::Write(files.Package(manifest) / "res/python/tools.py",
			"from .helper import VALUE\n"
			"def read(ctx, argv): return {'value': VALUE}\n");
		LifecycleFiles::Write(files.Package(manifest) / "manifest.json", manifest.dump());
		return manifest;
	};
	const auto first = writeRevision('a', 17, true);
	const auto publish = [&](const Json& manifest, int generation) {
		LifecycleFiles::Write(files.store / "registry.json", Json{{"schema_version", 1},
			{"generation", generation}, {"plugins", {{"failing_provider", {
				{"manifest", manifest}, {"generation", generation}, {"enabled", true}}}}}}.dump());
	};
	publish(first, 1);
	neurus::ApplicationCore app;
	app.InitializePlugins(neurus::plugin::PluginPaths{files.store, {}, {}, files.root / "env", {}});
	auto* manager = app.Plugins();
	ASSERT_NE(manager, nullptr);
	neurus::Editor editor(nullptr, app.RenderDefaults());
	editor.Initialize();
	editor.NewScene();
	ASSERT_TRUE(app.Script().Initialize());
	app.Script().SetEventQueue(&editor.GetEventQueue());
	const auto invoke = [&] {
		return app.ExecutePluginCommand({neurus::command::kPluginInvoke,
			{{"namespace", "failing_provider"}, {"command", "read"}, {"argv", Json::array()}}}, editor);
	};
	const auto failed = invoke();
	EXPECT_FALSE(failed.ok) << failed.message << ' ' << failed.details.dump();
	ASSERT_TRUE(app.Script().RunStringChecked(
		"import sys; assert 'neurus_plugins.failing_provider.helper' in sys.modules; "
		"assert 'neurus_plugins.failing_provider' not in sys.modules")) << app.Script().LastRunMessage();
	const auto revised = writeRevision('b', 19, false);
	publish(revised, 2);
	manager->Refresh();
	const auto blocked = manager->Info("failing_provider");
	ASSERT_TRUE(blocked);
	EXPECT_TRUE(blocked->pendingRestart) << blocked->diagnostic;
	EXPECT_FALSE(blocked->activeEnabled);
	EXPECT_FALSE(manager->Find("failing_provider", neurus::plugin::ContributionKind::Command, "read"));
	const auto stale = invoke();
	EXPECT_FALSE(stale.ok) << "The revised package must not reuse the old child helper";
	app.Script().Shutdown();
}

TEST(PluginLifecycleTest, UnloadedModuleOnlyProviderCanUpdateAfterInterpreterStarts)
{
	LifecycleFiles files;
	using Json = LifecycleFiles::Json;
	const auto consumer = LifecycleFiles::Manifest("lifecycle_consumer", 'c',
		{{"lifecycle_provider", ">=1,<2"}}, Json::array({
			{{"kind", "command"}, {"id", "read"}, {"entry", "tools:read"}}}));
	LifecycleFiles::Write(files.Package(consumer) / "res/python/tools.py",
		"from neurus_plugins.lifecycle_provider import VALUE\n"
		"def read(ctx, argv): return {'value': VALUE}\n");
	LifecycleFiles::Write(files.Package(consumer) / "manifest.json", consumer.dump());
	const auto first = files.Revision('a', 17);
	files.Publish(first, &consumer, 1);
	neurus::ApplicationCore app;
	app.InitializePlugins(neurus::plugin::PluginPaths{files.store, {}, {}, files.root / "env", {}});
	auto* manager = app.Plugins();
	ASSERT_NE(manager, nullptr);
	neurus::Editor editor(nullptr, app.RenderDefaults());
	editor.Initialize();
	editor.NewScene();
	ASSERT_TRUE(app.Script().Initialize());
	app.Script().SetEventQueue(&editor.GetEventQueue());
	ASSERT_TRUE(app.Script().RunStringChecked(
		"import sys; assert 'neurus_plugins.lifecycle_provider' not in sys.modules"));
	const auto updated = files.Revision('b', 19);
	files.Publish(updated, &consumer, 2);
	manager->Refresh();
	const auto provider = manager->Info("lifecycle_provider");
	ASSERT_TRUE(provider);
	EXPECT_TRUE(provider->activeEnabled) << provider->diagnostic;
	EXPECT_FALSE(provider->pendingRestart);
	const auto result = app.ExecutePluginCommand({neurus::command::kPluginInvoke,
		{{"namespace", "lifecycle_consumer"}, {"command", "read"}, {"argv", Json::array()}}}, editor);
	ASSERT_TRUE(result.ok) << result.message << ' ' << result.details.dump();
	EXPECT_EQ(result.details.at("result").at("value"), 19);
	app.Script().Shutdown();
}

TEST(PluginLifecycleTest, AppliedPendingPythonUpdateBeforeInterpreterNeedsSecondRestartOnNextRevision)
{
	LifecycleFiles files;
	using Json = LifecycleFiles::Json;
	files.provider["contributions"] = Json::array({
		{{"kind", "command"}, {"id", "run"}, {"entry", "tools:run"}}});
	const auto first = files.Revision('a', 1);
	files.Publish(first, nullptr, 1);
	neurus::ApplicationCore app;
	app.InitializePlugins(neurus::plugin::PluginPaths{files.store, {}, {}, files.root / "env", {}});
	auto* manager = app.Plugins();
	ASSERT_NE(manager, nullptr);
	ASSERT_TRUE(manager->Info("lifecycle_provider"));
	ASSERT_TRUE(manager->Info("lifecycle_provider")->activeEnabled);
	// Applying a queued update happens before the interpreter starts. The same
	// manager must observe both revisions, not be constructed after publication.
	files.Publish(first, nullptr, 2, true);
	manager->Refresh();
	ASSERT_TRUE(manager->Info("lifecycle_provider"));
	EXPECT_TRUE(manager->Info("lifecycle_provider")->pendingRestart);
	const auto updated = files.Revision('b', 2);
	files.Publish(updated, nullptr, 3);
	manager->Refresh();
	ASSERT_TRUE(manager->Info("lifecycle_provider"));
	EXPECT_TRUE(manager->Info("lifecycle_provider")->activeEnabled)
		<< manager->Info("lifecycle_provider")->diagnostic;
	EXPECT_FALSE(manager->Info("lifecycle_provider")->pendingRestart);
	neurus::Editor editor(nullptr, app.RenderDefaults());
	editor.Initialize();
	editor.NewScene();
	ASSERT_TRUE(app.Script().Initialize());
	app.Plugins()->SetInterpreterActive(true);
	app.Script().SetEventQueue(&editor.GetEventQueue());
	const auto invoke = app.ExecutePluginCommand({neurus::command::kPluginInvoke,
		{{"namespace", "lifecycle_provider"}, {"command", "run"}, {"argv", Json::array()}}}, editor);
	ASSERT_TRUE(invoke.ok) << invoke.message << ' ' << invoke.details.dump();
	EXPECT_EQ(invoke.details.at("result").at("value"), 2);
	const auto second = files.Revision('c', 3);
	files.Publish(second, nullptr, 4);
	manager->Refresh();
	const auto blocked = manager->Info("lifecycle_provider");
	ASSERT_TRUE(blocked);
	EXPECT_TRUE(blocked->pendingRestart)
		<< "The startup update was activated, but a subsequent revision needs another restart";
	EXPECT_FALSE(blocked->activeEnabled);
	EXPECT_FALSE(manager->Find("lifecycle_provider", neurus::plugin::ContributionKind::Command, "run"));
	app.Script().Shutdown();
	neurus::plugin::PluginManager fresh({files.store, {}, {}, files.root / "env", {}});
	ASSERT_TRUE(fresh.Info("lifecycle_provider"));
	EXPECT_TRUE(fresh.Info("lifecycle_provider")->activeEnabled);
	EXPECT_FALSE(fresh.Info("lifecycle_provider")->pendingRestart);
}
