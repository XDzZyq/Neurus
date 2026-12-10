#include <gtest/gtest.h>

#include "script/ScriptEngine.hpp"
#include "script/ScriptPolicy.hpp"

#include <filesystem>
#include <fstream>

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
