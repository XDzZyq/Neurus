#include "script/PluginUnitTests.hpp"

#include "script/PluginImports.hpp"

#include <chrono>
#include <stdexcept>

namespace neurus::script
{
namespace
{

std::string Utf8Path(const std::filesystem::path& path)
{
	const auto value = path.u8string();
	return {value.begin(), value.end()};
}

constexpr const char* kUnitSource = R"PY(
import json
import sys
import unittest

start, pattern, roots, edges = sys.argv[1:5]
roots = json.loads(roots)
set_plugin_dependencies(json.loads(edges), roots[-1][0], start)
builtins.__import__ = lambda name, globals=None, locals=None, fromlist=(), level=0: (
    check_plugin_imports(name, globals, fromlist, level),
    _original_import(name, globals, locals, fromlist, level))[1]
importlib.import_module = _guarded_import_module
for name, root in roots:
    mount_plugin_package(name, root)
suite = unittest.defaultTestLoader.discover(start, pattern=pattern)
result = unittest.TextTestRunner(verbosity=2).run(suite)
print('NEURUS_UNIT_RESULT:' + json.dumps({'tests': result.testsRun,
    'failures': len(result.failures), 'errors': len(result.errors)}), flush=True)
sys.exit(not result.wasSuccessful() or result.testsRun == 0)
)PY";

} // namespace

PluginUnitReport RunPluginUnitTests(const ScriptTestRequest& request,
	const std::filesystem::path& environment, const std::filesystem::path& configuredPython,
	bool staged)
{
	PluginUnitReport report;
	report.environment = environment;
	const auto bin = environment / "bin/python";
	const auto windows = environment / "Scripts/python.exe";
	report.python = std::filesystem::is_regular_file(bin) ? bin :
		std::filesystem::is_regular_file(windows) ? windows : configuredPython;
	if (!std::filesystem::is_regular_file(report.python) ||
	    (staged && (!std::filesystem::is_regular_file(environment / "pyvenv.cfg") ||
	                report.python == configuredPython)))
		throw std::runtime_error("Plugin unit-test Python executable is unavailable: venv=" +
			Utf8Path(environment) + ", bin=" + Utf8Path(bin) + ", Scripts=" +
			Utf8Path(windows) + ", configured=" + Utf8Path(configuredPython));
	nlohmann::json roots = nlohmann::json::array();
	for (const auto& [name, root] : request.providerRoots)
		roots.push_back({name, root});
	roots.push_back({request.nameSpace, request.pythonRoot});
	report.process = RunCapturedProcess(report.python,
		{"-I", "-c", std::string(kPluginImportSource) + kUnitSource,
		 request.testsPath, request.pattern, roots.dump(),
		 nlohmann::json(request.providerDependencies).dump()}, std::chrono::seconds(300));
	return report;
}

} // namespace neurus::script
