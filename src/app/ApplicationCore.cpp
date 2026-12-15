#include "app/ApplicationCore.hpp"

#include "app/Preferences.hpp"

#include "asset/Project.hpp"
#include "asset/AssetStore.hpp"
#include "asset/PinnedResourceSession.hpp"
#include "shader/BuiltInRenderData.hpp"
#include "shader/registrations/ShaderRegistration.hpp"
#include "editor/components/EditorComponent.hpp"
#include "editor/components/HistoryComponent.hpp"
#include "asset/components/ConfigComponent.hpp"
#include "asset/components/ExportComponent.hpp"
#include "asset/components/GraphComponent.hpp"
#include "asset/components/ResourceComponent.hpp"
#include "asset/components/SceneComponent.hpp"
#include "asset/components/UIComponent.hpp"
#include "command/Commands.hpp"
#include "core/Log.hpp"
#include "editor/Editor.hpp"
#include "editor/RenderManager.hpp"
#include "script/ScriptConsole.hpp"
#include "script/ScriptEngine.hpp"
#include "script/ScriptPolicy.hpp"
#include "plugin/PluginManager.hpp"
#include "platform/PlatformProcess.hpp"

#include <algorithm>
#include <tuple>
#include <chrono>
#include <cstdint>
#include <exception>
#include <functional>
#include <fstream>
#include <iterator>
#include <iomanip>
#include <optional>
#include <sstream>
#include <string_view>
#include <stdexcept>
#include <utility>
#include <vector>

namespace neurus
{
namespace
{

/**
 * @brief Converts a path to the UTF-8 string the editor and project layer take.
 *
 * path::string() is the ANSI code page on MSVC and throws beyond it.
 */
std::string Utf8Path(const std::filesystem::path& path)
{
	const std::u8string utf8 = path.u8string();
	return std::string(utf8.begin(), utf8.end());
}

std::filesystem::path FromUtf8(const std::string& value)
{
	return std::filesystem::path(std::u8string(value.begin(), value.end()));
}

/**
 * @brief Registers the live editor components on a project serializer.
 *
 * Order matters: the resource pool is registered first, before the scene
 * resolves its references against it.
 *
 * @param uiLayout Opaque UI layout blob, carried through unchanged. A headless
 *                 caller passes an empty string.
 */
void RegisterProjectComponents(project::Project& proj, Editor& editor, std::string& uiLayout)
{
	// Resource pool first: the Scene's ID references resolve against it.
	auto& render = editor.GetRenderManager();
	auto& resources = editor.GetResourceManager();
	proj.Register<project::ResourceComponent>(resources);
	proj.Register<project::SceneComponent>(editor.GetScene(), editor.GetResourceManager());
	proj.Register<project::ConfigComponent>(editor.GetRenderConfigData());

	proj.Register<project::GraphComponent>(render.GraphData(), resources, render.Problems());
	proj.Register<project::ExportComponent>(resources, editor.GetExportState());
	proj.Register<project::UIComponent>(uiLayout);
	// History, then editor view state: both are appended-last nodes, so legacy
	// files that lack them load cleanly (each Load() falls back).
	proj.Register<project::HistoryComponent>(editor.GetOperations());
	proj.Register<project::EditorComponent>(editor.GetViewport(), resources);
}

const char* ScriptKindName(ScriptLineKind kind)
{
	switch (kind)
	{
	case ScriptLineKind::Input: return "input";
	case ScriptLineKind::Output: return "output";
	case ScriptLineKind::Error: return "error";
	case ScriptLineKind::Result: return "result";
	}
	return "unknown";
}

constexpr std::size_t kMaxScriptOutput = 1024 * 1024;
constexpr std::size_t kMaxConsoleLine = 64 * 1024;

void AppendLimited(std::string& target, const std::string& text, std::size_t limit)
{
	if (target.size() >= limit)
		return;

	const std::size_t remaining = limit - target.size();
	if (text.size() <= remaining)
	{
		target += text;
		return;
	}
	target.append(text, 0, remaining);
	target += "\n[truncated]\n";
}

command::Json StringArrayJson(const std::vector<std::string>& values)
{
	command::Json array = command::Json::array();
	for (const auto& value : values)
		array.push_back(value);
	return array;
}

command::Json ReadPluginConfig(const std::filesystem::path& path)
{
	std::ifstream file(path, std::ios::binary);
	if (!file)
	{
		std::error_code error;
		const bool exists = std::filesystem::exists(path, error);
		if (error || exists)
			throw std::runtime_error("Cannot read plugin configuration: " + Utf8Path(path));
		return command::Json::object();
	}
	const std::string source((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
	std::string json;
	json.reserve(source.size());
	bool inString = false;
	bool escaped = false;
	bool lineComment = false;
	bool blockComment = false;
	for (std::size_t i = 0; i < source.size(); ++i)
	{
		const char c = source[i];
		const char next = i + 1 < source.size() ? source[i + 1] : '\0';
		if (lineComment)
		{
			if (c == '\n') { lineComment = false; json += '\n'; }
			continue;
		}
		if (blockComment)
		{
			if (c == '*' && next == '/') { blockComment = false; ++i; }
			continue;
		}
		if (inString)
		{
			json += c;
			if (escaped) escaped = false;
			else if (c == '\\') escaped = true;
			else if (c == '"') inString = false;
			continue;
		}
		if (c == '"') { inString = true; json += c; }
		else if (c == '/' && next == '/') { lineComment = true; ++i; }
		else if (c == '/' && next == '*') { blockComment = true; ++i; }
		else json += c;
	}
	if (blockComment || inString)
		throw std::runtime_error("Unterminated comment or string in plugin configuration: " + Utf8Path(path));
	auto result = command::Json::parse(json);
	if (!result.is_object())
		throw std::runtime_error("Plugin configuration must be a JSON object: " + Utf8Path(path));
	return result;
}

void MergeMissingConfig(command::Json& saved, const command::Json& defaults)
{
	for (auto it = defaults.begin(); it != defaults.end(); ++it)
	{
		if (!saved.contains(it.key())) saved[it.key()] = it.value();
		else if (saved[it.key()].is_object() && it.value().is_object())
			MergeMissingConfig(saved[it.key()], it.value());
	}
}

command::Json EffectivePluginConfig(const plugin::PluginDescriptor& descriptor)
{
	command::Json saved = ReadPluginConfig(descriptor.configPath);
	const auto packageDefaults = descriptor.packageRoot / "config.jsonc";
	if (std::filesystem::is_regular_file(packageDefaults))
		MergeMissingConfig(saved, ReadPluginConfig(packageDefaults));
	return saved;
}

command::Json PluginDescriptorJson(const plugin::PluginDescriptor& descriptor)
{
	command::Json contributions = command::Json::array();
	for (const auto& contribution : descriptor.contributions)
	{
		if (contribution.kind != plugin::ContributionKind::Script &&
		    contribution.kind != plugin::ContributionKind::Command) continue;
		const char* kind = contribution.kind == plugin::ContributionKind::Script ? "script"
			: "command";
		contributions.push_back({{"kind", kind}, {"id", contribution.id},
		                         {"label", contribution.label}});
	}
	command::Json exports = command::Json::array();
	for (const auto& entry : descriptor.exports)
		exports.push_back({{"id", entry.id}, {"type", entry.type}, {"uid", entry.uid},
		                   {"source", Utf8Path(entry.source)}});
	return {{"namespace", descriptor.nameSpace}, {"name", descriptor.name},
	        {"display_name", descriptor.displayName}, {"version", descriptor.version},
	        {"generation", descriptor.generation}, {"enabled", descriptor.activeEnabled},
	        {"desired_enabled", descriptor.desiredEnabled},
	        {"pending_restart", descriptor.pendingRestart},
	        {"diagnostic", descriptor.diagnostic}, {"contributions", contributions},
	        {"exports", exports}};
}

} // namespace

ApplicationCore::ApplicationCore()
	: m_renderDefaults(std::make_shared<const BuiltInRenderData>())
	, m_preferences(std::make_unique<Preferences>())
	, m_script(std::make_unique<ScriptEngine>())
{
}

ApplicationCore::~ApplicationCore()
{
	// Python globals may retain package files until interpreter shutdown.
	m_script->Shutdown();
	if (m_plugins != nullptr)
	{
		m_plugins->SetInterpreterActive(false);
		m_plugins->EndRuntimeLease();
	}
}

void ApplicationCore::InitializePlugins(const plugin::PluginPaths& paths)
{
	m_plugins = std::make_unique<plugin::PluginManager>(paths);
	m_script->SetPluginPackageMounted([this](const std::string& nameSpace,
	                                        const std::string& pythonRoot)
	{
		if (!m_plugins) return;
		const auto descriptor = m_plugins->Info(nameSpace);
		if (descriptor && descriptor->pythonRoot.lexically_normal() ==
		    FromUtf8(pythonRoot).lexically_normal())
			m_plugins->MarkPythonPackageLoaded(nameSpace, descriptor->manifestDigest);
	});
}

command::CommandResult ApplicationCore::InvokePluginScript(const std::string& nameSpace,
	                                                        const std::string& scriptId,
	                                                        Editor& editor,
	                                                        std::uint64_t generation)
{
	if (m_plugins == nullptr)
		return command::CommandResult::Failure(command::CommandErrorCode::Internal,
		                                      "Plugin catalog is not initialized.");
	if (m_script->IsReady()) m_plugins->SetInterpreterActive(true);
	try { m_plugins->Refresh(); }
	catch (const std::exception& error)
	{
		return command::CommandResult::Failure(command::CommandErrorCode::IoError, error.what());
	}
	const auto resolved = m_plugins->Find(nameSpace, plugin::ContributionKind::Script, scriptId);
	if (!resolved || (generation != 0 && generation != m_plugins->Snapshot().generation))
		return command::CommandResult::Failure(command::CommandErrorCode::InvalidArgument,
		                                      "Plugin script is unavailable or its selection is stale.");
	if (!m_script->IsReady())
		return command::CommandResult::Failure(command::CommandErrorCode::Internal,
		                                      "Scripting is not initialized.");
	ScriptEntryRequest entry;
	entry.nameSpace = nameSpace;
	entry.version = resolved->plugin.version;
	entry.contribution = scriptId;
	entry.entry = resolved->contribution.entry;
	entry.pythonRoot = Utf8Path(resolved->plugin.pythonRoot);
	entry.resourceRoot = Utf8Path(resolved->plugin.packageRoot);
	entry.projectRoot = ScriptProjectRoot();
	entry.source = "menu";
	try
	{
		std::tie(entry.providerRoots, entry.providerDependencies) = m_plugins->ProviderPlan(nameSpace);
	}
	catch (const std::exception& error)
	{
		return command::CommandResult::Failure(command::CommandErrorCode::InvalidArgument, error.what());
	}
	try { entry.config = EffectivePluginConfig(resolved->plugin); }
	catch (const std::exception& error)
	{
		return command::CommandResult::Failure(command::CommandErrorCode::IoError, error.what());
	}
	ScriptContext context;
	editor.UpdateScriptContext(context);
	ScriptPolicy policy = m_preferences->MakeScriptPolicy(entry.projectRoot);
	policy.readRoots.push_back(entry.resourceRoot);
	for (const auto& [name, root] : entry.providerRoots)
	{
		(void)name;
		policy.readRoots.push_back(Utf8Path(FromUtf8(root).parent_path().parent_path()));
	}
	const ScriptEntryResult outcome = m_script->InvokeEntry(entry, &context, &policy);
	if (!outcome.ok)
		return command::CommandResult::Failure(command::CommandErrorCode::ScriptError,
		                                      m_script->LastRunMessage());
	return command::CommandResult::Success({{"result", outcome.value}});
}

command::CommandResult ApplicationCore::ExecutePluginCommand(
	const command::CommandRequest& request, Editor& editor)
{
	if (m_plugins == nullptr)
		return command::CommandResult::Failure(command::CommandErrorCode::Internal,
		                                      "Plugin catalog is not initialized.");
	if (m_script->IsReady()) m_plugins->SetInterpreterActive(true);
	try { m_plugins->Refresh(); }
	catch (const std::exception& error)
	{
		return command::CommandResult::Failure(command::CommandErrorCode::IoError, error.what());
	}
	if (request.name == command::kPluginList)
	{
		const auto snapshot = m_plugins->Snapshot();
		const std::string validationEnvironment = EnvironmentValue("NEURUS_PLUGIN_VALIDATION_ENV");
		if (!validationEnvironment.empty() &&
		    FromUtf8(validationEnvironment) == m_plugins->EnvironmentRoot())
		{
			for (const auto& descriptor : snapshot.plugins)
			{
				if (!descriptor.activeEnabled) continue;
				for (const auto& library : descriptor.libraries)
				{
					const std::string source = Utf8Path(library.source);
					try
					{
						const auto revision = descriptor.nameSpace + ":" + source;
						std::vector<PinnedResourceExport> exports;
						for (const auto& entry : descriptor.exports)
							if (entry.source == library.source)
								exports.push_back({entry.id, entry.type, entry.uid, revision});
						auto session = std::make_shared<PinnedResourceSession>(
							std::vector<PinnedResourceDocument>{{revision,
								AssetStore::Open(descriptor.packageRoot).Bind(source), library.document}},
							std::move(exports));
						session->ValidateDocument(revision);
					}
					catch (const std::exception& error)
					{
						return command::CommandResult::Failure(command::CommandErrorCode::InvalidArgument,
							descriptor.nameSpace + "/" + source + ": " + error.what());
					}
				}
			}
		}
		command::Json plugins = command::Json::array();
		for (const auto& descriptor : snapshot.plugins)
			plugins.push_back(PluginDescriptorJson(descriptor));
		return command::CommandResult::Success({{"generation", snapshot.generation},
		                                       {"plugins", plugins}, {"diagnostic", snapshot.diagnostic}});
	}
	if (request.name == command::kPluginInfo)
	{
		if (!request.args.contains("namespace") || !request.args["namespace"].is_string())
			return command::CommandResult::Failure(command::CommandErrorCode::InvalidArgument,
			                                      "'namespace' must be a string.");
		const auto descriptor = m_plugins->Info(request.args["namespace"].get<std::string>());
		if (!descriptor)
			return command::CommandResult::Failure(command::CommandErrorCode::InvalidArgument,
			                                      "Plugin is not installed.");
		return command::CommandResult::Success(PluginDescriptorJson(*descriptor));
	}
	if (request.name == command::kPluginTest)
	{
		if (!request.args.contains("namespace") || !request.args["namespace"].is_string())
			return command::CommandResult::Failure(command::CommandErrorCode::InvalidArgument,
			                                      "'namespace' must be a string.");
		const std::string nameSpace = request.args["namespace"].get<std::string>();
		const auto descriptor = m_plugins->Info(nameSpace);
		if (!descriptor || !descriptor->activeEnabled || !descriptor->testsPath)
			return command::CommandResult::Failure(command::CommandErrorCode::InvalidArgument,
			                                      "Plugin tests are not declared or enabled.");
		if (descriptor->testsRunner != "unittest")
			return command::CommandResult::Failure(command::CommandErrorCode::InvalidArgument,
			                                      "Unsupported plugin test runner.");
		ScriptTestRequest tests;
		tests.nameSpace = nameSpace;
		tests.pythonRoot = Utf8Path(descriptor->pythonRoot);
		try
		{
			tests.testsPath = Utf8Path(plugin::PluginManager::ResolveDirectoryPath(
				descriptor->packageRoot, *descriptor->testsPath));
		}
		catch (const std::exception& error)
		{
			return command::CommandResult::Failure(command::CommandErrorCode::IoError, error.what());
		}
		tests.pattern = descriptor->testsPattern;
		try
		{
			std::tie(tests.providerRoots, tests.providerDependencies) = m_plugins->ProviderPlan(nameSpace);
		}
		catch (const std::exception& error)
		{
			return command::CommandResult::Failure(command::CommandErrorCode::InvalidArgument, error.what());
		}
		if (descriptor->testsMode == "unit")
		{
			// A unit suite runs outside the live interpreter. -I prevents the
			// caller's working directory or PYTHONPATH from changing discovery.
			try
			{
				const auto environment = m_plugins->EnvironmentRoot();
				const auto executable = m_plugins->PythonExecutable();
				const auto stagedPython = environment / "bin/python";
				const auto windowsPython = environment / "Scripts/python.exe";
				const auto validationEnvironment = EnvironmentValue("NEURUS_PLUGIN_VALIDATION_ENV");
				const bool staged = !validationEnvironment.empty() &&
					FromUtf8(validationEnvironment) == environment;
				const auto python = std::filesystem::is_regular_file(stagedPython) ? stagedPython :
					std::filesystem::is_regular_file(windowsPython) ? windowsPython : executable;
			if (!std::filesystem::is_regular_file(python) ||
			    (staged && (!std::filesystem::is_regular_file(environment / "pyvenv.cfg") ||
			                python == executable)))
					return command::CommandResult::Failure(command::CommandErrorCode::IoError,
						"Plugin unit-test Python executable is unavailable: venv=" +
						Utf8Path(environment) + ", bin=" + Utf8Path(stagedPython) +
						", Scripts=" + Utf8Path(windowsPython) + ", configured=" +
						Utf8Path(executable));
				command::Json roots = command::Json::array();
				for (const auto& [name, root] : tests.providerRoots)
					roots.push_back({name, root});
				roots.push_back({tests.nameSpace, tests.pythonRoot});
				const std::string source = R"PY(import builtins, importlib, importlib.util, json, pathlib, sys, types, unittest
start, pattern, roots, edges = sys.argv[1:5]
permissions = {name: set(providers) for name, providers in json.loads(edges)}
owner = json.loads(roots)[-1][0]
tests_root = pathlib.Path(start).resolve()
original_import = builtins.__import__
resolve_name = importlib.util.resolve_name
original_import_module = importlib.import_module
def declared_owner(namespace, filename):
    if filename:
        try:
            if pathlib.Path(filename).resolve().is_relative_to(tests_root):
                return owner
        except (OSError, ValueError, TypeError):
            pass
    parts = namespace.split('.')
    if len(parts) > 1 and parts[0] == 'neurus_plugins':
        return parts[1]
    return None
def origin_from_frame(frame):
    while frame:
        found = declared_owner(frame.f_globals.get('__name__', ''),
                               frame.f_globals.get('__file__'))
        if found:
            return found
        frame = frame.f_back
    return None
def check_edge(origin, target):
    if origin and target.startswith('neurus_plugins.'):
        destination = target.split('.')[1]
        if destination != origin and destination not in permissions.get(origin, ()):
            raise ImportError("plugin '%s' has not declared provider '%s'" % (origin, destination))
def guarded_import_module(name, package=None):
    target = resolve_name(name, package) if name.startswith('.') else name
    check_edge(origin_from_frame(sys._getframe(1)), target)
    return original_import_module(name, package)
def guarded_import(name, globals=None, locals=None, fromlist=(), level=0):
    if globals:
        caller = globals.get('__package__') or globals.get('__name__', '')
        origin = declared_owner(globals.get('__name__', ''), globals.get('__file__'))
        if origin:
            package = globals.get('__package__') or caller.rpartition('.')[0]
            target = resolve_name('.' * level + name, package) if level else name
            targets = [target]
            if target == 'neurus_plugins':
                targets.extend(target + '.' + child for child in fromlist or () if isinstance(child, str))
            for target in targets:
                check_edge(origin, target)
    return original_import(name, globals, locals, fromlist, level)
builtins.__import__ = guarded_import
importlib.import_module = guarded_import_module
parent = types.ModuleType('neurus_plugins')
parent.__path__ = []
sys.modules['neurus_plugins'] = parent
for name, root in json.loads(roots):
    key = 'neurus_plugins.' + name
    initializer = pathlib.Path(root) / '__init__.py'
    if initializer.is_file():
        spec = importlib.util.spec_from_file_location(key, initializer, submodule_search_locations=[root])
        module = importlib.util.module_from_spec(spec)
        sys.modules[key] = module
        spec.loader.exec_module(module)
    else:
        module = types.ModuleType(key)
        module.__package__ = key
        module.__path__ = [root]
        sys.modules[key] = module
    setattr(parent, name, module)
suite = unittest.defaultTestLoader.discover(start, pattern=pattern)
result = unittest.TextTestRunner(verbosity=2).run(suite)
print('NEURUS_UNIT_RESULT:' + json.dumps({'tests': result.testsRun,
    'failures': len(result.failures), 'errors': len(result.errors)}), flush=True)
sys.exit(not result.wasSuccessful() or result.testsRun == 0)
)PY";
				const auto report = RunCapturedProcess(python,
					{"-I", "-c", source, tests.testsPath,
					 tests.pattern, roots.dump(), command::Json(tests.providerDependencies).dump()},
					std::chrono::seconds(300));
				command::Json counts = nullptr;
				constexpr std::string_view marker = "NEURUS_UNIT_RESULT:";
				const auto position = report.output.rfind(marker);
				if (position != std::string::npos)
				{
				const auto end = report.output.find('\n', position);
				counts = command::Json::parse(report.output.substr(
					position + marker.size(), end == std::string::npos ? end : end - position - marker.size()));
				}
				const command::Json details{{"output", report.output}, {"stderr", report.error},
					{"result", counts}, {"python_executable", Utf8Path(python)},
					{"python_environment", Utf8Path(environment)}};
				if (!report.timedOut && report.exitCode == 0 && counts.is_object() &&
				    counts.value("tests", 0) > 0 && counts.value("failures", 1) == 0 &&
				    counts.value("errors", 1) == 0)
					return command::CommandResult::Success(details);
				return command::CommandResult::Failure(command::CommandErrorCode::ScriptError,
					"Plugin unit tests failed or did not run.", details);
			}
			catch (const std::exception& error)
			{
				return command::CommandResult::Failure(command::CommandErrorCode::IoError, error.what());
			}
		}
		if (descriptor->testsMode != "host")
			return command::CommandResult::Failure(command::CommandErrorCode::InvalidArgument,
				"Unsupported plugin test mode.");
		ScriptPolicy policy = m_preferences->MakeScriptPolicy(ScriptProjectRoot());
		policy.readRoots.push_back(Utf8Path(descriptor->packageRoot));
		for (const auto& [name, root] : tests.providerRoots)
		{
			(void)name;
			policy.readRoots.push_back(Utf8Path(FromUtf8(root).parent_path().parent_path()));
		}
		ScriptContext context;
		editor.UpdateScriptContext(context);
		ScriptConsoleBuffer& stream = m_script->Console();
		const std::uint64_t lastSeq = stream.Size() ? stream.At(stream.Size() - 1).seq : 0;
		const ScriptEntryResult outcome = m_script->RunPluginTests(tests, &context, &policy);
		std::string output;
		std::string error;
		for (std::size_t i = 0; i < stream.Size(); ++i)
		{
			const auto line = stream.At(i);
			if (line.seq <= lastSeq) continue;
			AppendLimited(line.kind == ScriptLineKind::Error ? error : output,
				line.text, kMaxScriptOutput);
		}
		const command::Json details{{"output", output}, {"stderr", error},
		                            {"result", outcome.value}};
		if (outcome.ok) return command::CommandResult::Success(details);
		return command::CommandResult::Failure(command::CommandErrorCode::ScriptError,
			m_script->LastRunMessage(), details);
	}
	if (request.name != command::kPluginInvoke)
		return command::CommandResult::Failure(command::CommandErrorCode::InvalidArgument,
		                                      "Unknown plugin command: " + request.name);
	const auto& args = request.args;
	if (!args.contains("namespace") || !args["namespace"].is_string()
	    || !args.contains("command") || !args["command"].is_string()
	    || !args.contains("argv") || !args["argv"].is_array())
		return command::CommandResult::Failure(command::CommandErrorCode::InvalidArgument,
		                                      "Expected namespace, command and argv.");
	std::vector<std::string> argv;
	if (args["argv"].size() > 256)
		return command::CommandResult::Failure(command::CommandErrorCode::InvalidArgument,
		                                      "Too many plugin arguments.");
	for (const auto& arg : args["argv"])
	{
		if (!arg.is_string() || arg.get<std::string>().size() > 64 * 1024)
			return command::CommandResult::Failure(command::CommandErrorCode::InvalidArgument,
			                                      "Plugin arguments must be bounded strings.");
		argv.push_back(arg.get<std::string>());
	}
	const std::string nameSpace = args["namespace"].get<std::string>();
	const std::string commandId = args["command"].get<std::string>();
	if (args.contains("kind") && !args["kind"].is_string())
		return command::CommandResult::Failure(command::CommandErrorCode::InvalidArgument,
		                                      "Plugin kind must be a string.");
	const std::string kind = args.value("kind", std::string("command"));
	if (kind != "command" && kind != "script")
		return command::CommandResult::Failure(command::CommandErrorCode::InvalidArgument,
		                                      "Plugin kind must be command or script.");
	if (kind == "script" && !argv.empty())
		return command::CommandResult::Failure(command::CommandErrorCode::InvalidArgument,
		                                      "Plugin scripts do not accept argv.");
	const auto resolved = m_plugins->Find(nameSpace,
		kind == "script" ? plugin::ContributionKind::Script : plugin::ContributionKind::Command,
		commandId);
	if (!resolved)
		return command::CommandResult::Failure(command::CommandErrorCode::InvalidArgument,
		                                      "Plugin command is unavailable.");
	ScriptEntryRequest entry;
	entry.nameSpace = nameSpace;
	entry.version = resolved->plugin.version;
	entry.contribution = commandId;
	entry.entry = resolved->contribution.entry;
	entry.pythonRoot = Utf8Path(resolved->plugin.pythonRoot);
	entry.resourceRoot = Utf8Path(resolved->plugin.packageRoot);
	entry.projectRoot = ScriptProjectRoot();
	entry.source = "cli";
	entry.argv = std::move(argv);
	entry.command = kind == "command";
	try
	{
		std::tie(entry.providerRoots, entry.providerDependencies) = m_plugins->ProviderPlan(nameSpace);
	}
	catch (const std::exception& error)
	{
		return command::CommandResult::Failure(command::CommandErrorCode::InvalidArgument, error.what());
	}
	try { entry.config = EffectivePluginConfig(resolved->plugin); }
	catch (const std::exception& error)
	{
		return command::CommandResult::Failure(command::CommandErrorCode::IoError, error.what());
	}
	ScriptPolicy policy = m_preferences->MakeScriptPolicy(entry.projectRoot);
	policy.readRoots.push_back(entry.resourceRoot);
	for (const auto& [name, root] : entry.providerRoots)
	{
		(void)name;
		policy.readRoots.push_back(Utf8Path(FromUtf8(root).parent_path().parent_path()));
	}
	ScriptConsoleBuffer& stream = m_script->Console();
	const std::uint64_t lastSeq = stream.Size() > 0 ? stream.At(stream.Size() - 1).seq : 0;
	ScriptContext context;
	editor.UpdateScriptContext(context);
	const ScriptEntryResult outcome = m_script->InvokeEntry(entry, &context, &policy);
	std::string output;
	std::string error;
	for (std::size_t i = 0; i < stream.Size(); ++i)
	{
		const auto line = stream.At(i);
		if (line.seq <= lastSeq) continue;
		if (line.kind == ScriptLineKind::Error) AppendLimited(error, line.text, kMaxScriptOutput);
		else if (line.kind == ScriptLineKind::Output)
			AppendLimited(output, line.text, kMaxScriptOutput);
	}
	const command::Json details{{"output", output}, {"stderr", error},
	                            {"result", outcome.value}, {"help", outcome.help}};
	if (outcome.ok) return command::CommandResult::Success(details);
	const auto code = m_script->LastRunStatus() == ScriptRunStatus::SandboxViolation
		? command::CommandErrorCode::ScriptSandboxViolation : command::CommandErrorCode::ScriptError;
	return command::CommandResult::Failure(code, m_script->LastRunMessage(), details);
}

void ApplicationCore::LoadPreferences()
{
	const std::string path = Preferences::DefaultPath();
	const Preferences::LoadResult result = m_preferences->Load(path);
	if (result == Preferences::LoadResult::Corrupt)
	{
		NEURUS_ERR("[ApplicationCore] Preferences at " << path
		          << " are corrupt; moving them aside and using defaults");
		Preferences::Backup(path);
	}
}

bool ApplicationCore::InitializeScripting(Editor& editor, const std::vector<std::string>& preload)
{
	m_script->SetEventQueue(&editor.GetEventQueue());
	if (m_plugins != nullptr)
	{
		try
		{
			const auto pending = m_plugins->ApplyPending();
			if (!pending.success)
				NEURUS_ERR("[ApplicationCore] Pending plugin environment change: "
				           << pending.code << ": " << pending.message);
			m_plugins->BeginRuntimeLease();
		}
		catch (const std::exception& error)
		{
			NEURUS_ERR("[ApplicationCore] Plugin runtime lease failed: " << error.what());
			return false;
		}
	}
	if (!m_script->Initialize(m_plugins ? Utf8Path(m_plugins->EnvironmentRoot()) : std::string{}))
	{
		if (m_plugins != nullptr) m_plugins->EndRuntimeLease();
		NEURUS_ERR("[ApplicationCore] Script engine failed to initialize; "
		          "script.* commands will report it as unavailable");
		return false;
	}
	if (m_plugins != nullptr) m_plugins->SetInterpreterActive(true);

	if (!preload.empty())
	{
		// Before the first frame: a heavy import is paid here, once, instead of
		// stalling the first script that needs it. A failure is reported and does
		// not abort startup. The line also lands in the console buffer, which is
		// what the UI panel and `script console` read.
		for (const ScriptPreloadResult& result : m_script->Preload(preload))
		{
			std::ostringstream line;
			if (!result.ok)
			{
				line << "preload " << result.package << " failed: " << result.error;
			}
			else
			{
				line << "preload " << result.package << ": " << std::fixed
				     << std::setprecision(3) << result.loadSeconds << "s ("
				     << (result.cached ? "cached" : "loaded") << ")";
			}

			const std::string text = line.str();
			m_script->Console().Append(
				result.ok ? ScriptLineKind::Output : ScriptLineKind::Error, text + "\n");
			if (result.ok)
			{
				NEURUS_LOG("[ApplicationCore] " << text);
			}
			else
			{
				NEURUS_ERR("[ApplicationCore] " << text);
			}
		}
	}
	UpdateScriptReloadRoots();
	return true;
}

bool ApplicationCore::CreateDefaultDocument(Editor& editor, const std::filesystem::path& objPath,
                                            std::string& error)
{
	try
	{
		editor.NewScene();
		editor.CreateDefaultScene(Utf8Path(objPath));
		editor.ClearDirty();
		editor.UploadSceneResources();
	}
	catch (const std::exception& e)
	{
		error = e.what();
		NEURUS_ERR("[ApplicationCore] Failed to create the default document: " << e.what());
		return false;
	}

	// A new document has no file yet: clearing the path here is what stops a
	// failed project.open from leaving a later save pointed at the old project.
	m_projectPath.clear();
	UpdateScriptReloadRoots();
	return true;
}

bool ApplicationCore::LoadProject(const std::filesystem::path& path, Editor& editor,
                                  std::string& uiLayout, std::string& error)
{
	std::error_code fileError;
	if (!std::filesystem::is_regular_file(path, fileError))
	{
		error = "Project file not found: " + Utf8Path(path);
		NEURUS_ERR("[ApplicationCore] " << error);
		return false;
	}

	try
	{
		editor.BeginLoad();
		project::Project proj;
		RegisterProjectComponents(proj, editor, uiLayout);
		proj.Load(Utf8Path(path));
		editor.FinishLoad();
	}
	catch (const std::exception& e)
	{
		error = e.what();
		NEURUS_ERR("[ApplicationCore] Failed to open project: " << e.what());
		return false;
	}

	m_projectPath = Utf8Path(path);
	UpdateScriptReloadRoots();
	return true;
}

bool ApplicationCore::SaveProject(const std::filesystem::path& path, Editor& editor,
                                  const std::string& uiLayout, std::string& error)
{
	if (path.empty())
	{
		error = "No project path is set.";
		NEURUS_ERR("[ApplicationCore] " << error);
		return false;
	}

	try
	{
		std::string layout = uiLayout;
		project::Project proj;
		RegisterProjectComponents(proj, editor, layout);
		proj.Save(Utf8Path(path));
		editor.ClearDirty();
	}
	catch (const std::exception& e)
	{
		error = e.what();
		NEURUS_ERR("[ApplicationCore] Failed to save project: " << e.what());
		return false;
	}

	m_projectPath = Utf8Path(path);
	UpdateScriptReloadRoots();
	return true;
}

command::CommandResult ApplicationCore::ExecuteScript(const command::CommandRequest& request,
                                                      Editor& editor)
{
	ScriptEngine& script = *m_script;
	const Preferences& preferences = *m_preferences;
	const std::string projectRoot = ScriptProjectRoot();

	if (!script.IsReady())
	{
		return command::CommandResult::Failure(command::CommandErrorCode::Internal,
		                                      "Scripting is not initialized.");
	}

	const command::Json& args = request.args;
	ScriptConsoleBuffer& console = script.Console();

	if (request.name == command::kScriptInfo)
	{
		const bool ready = script.IsReady();

		// Bound the module list so a long session's `script info` stays small;
		// the truncated flag tells the caller the count is a prefix.
		constexpr std::size_t kMaxReportedModules = 200;
		command::Json modules = command::Json::array();
		std::size_t moduleCount = 0;
		if (ready)
		{
			const std::vector<ScriptModuleInfo> loaded = script.LoadedModules();
			moduleCount = loaded.size();
			const std::size_t limit = std::min<std::size_t>(loaded.size(), kMaxReportedModules);
			for (std::size_t i = 0; i < limit; ++i)
			{
				const ScriptModuleInfo& module = loaded[i];
				modules.push_back({
					{"name", module.name},
					{"origin", module.origin},
					{"seconds", module.loadSeconds},
					{"project", module.projectLocal},
					{"cached", module.cached},
				});
			}
		}

		// The summary is the host policy every external script command uses, not
		// a record of the last run. UI runs are trusted and never see this policy.
		const ScriptPolicy sandboxPolicy = preferences.MakeScriptPolicy(projectRoot);
		const std::uint64_t memoryLimitMb =
			sandboxPolicy.memoryLimitBytes / (1024ULL * 1024ULL);
		return command::CommandResult::Success({
			{"ready", ready},
			{"python_version", script.PythonVersion()},
			{"environment", script.EnvironmentPath()},
			{"console_lines", console.Size()},
			{"modules", modules},
			{"module_count", moduleCount},
			{"modules_truncated", moduleCount > modules.size()},
			{"sandbox", {
				{"read_roots", StringArrayJson(sandboxPolicy.readRoots)},
				{"write_roots", StringArrayJson(sandboxPolicy.writeRoots)},
				{"blocked_modules", StringArrayJson(sandboxPolicy.blockedModules)},
				{"network", sandboxPolicy.allowNetwork},
				{"subprocess", sandboxPolicy.allowSubprocess},
				{"ctypes", sandboxPolicy.allowCtypes},
				{"time_limit_s", std::chrono::duration<double>(
					sandboxPolicy.wallClockLimit).count()},
				{"memory_limit_mb", memoryLimitMb},
			}},
		});
	}

	if (request.name == command::kScriptConsole)
	{
		int tail = 50;
		if (args.contains("tail"))
		{
			if (!args["tail"].is_number_integer())
			{
				return command::CommandResult::Failure(
					command::CommandErrorCode::InvalidArgument,
					"'tail' must be a positive integer.");
			}
			tail = args["tail"].get<int>();
			if (tail <= 0)
			{
				return command::CommandResult::Failure(
					command::CommandErrorCode::InvalidArgument,
					"'tail' must be a positive integer.");
			}
		}

		const std::size_t total = console.Size();
		const std::size_t first = total > static_cast<std::size_t>(tail)
			? total - static_cast<std::size_t>(tail)
			: 0;
		command::Json lines = command::Json::array();
		std::size_t emitted = 0;
		bool truncated = false;
		for (std::size_t i = first; i < total; ++i)
		{
			const ScriptLine line = console.At(i);
			std::string text = line.text;
			if (text.size() > kMaxConsoleLine)
			{
				text.resize(kMaxConsoleLine);
				text += "\n[truncated]\n";
			}
			if (emitted >= kMaxScriptOutput)
			{
				truncated = true;
				break;
			}
			if (emitted + text.size() > kMaxScriptOutput)
			{
				text.resize(kMaxScriptOutput - emitted);
				text += "\n[truncated]\n";
				truncated = true;
			}
			emitted += text.size();
			lines.push_back({
				{"seq", line.seq},
				{"kind", ScriptKindName(line.kind)},
				{"text", std::move(text)},
			});
			if (truncated)
				break;
		}
		return command::CommandResult::Success({
			{"lines", lines},
			{"count", lines.size()},
			{"total", total},
			{"truncated", truncated},
		});
	}

	if (request.name == command::kScriptClear)
	{
		console.Clear();
		return command::CommandResult::Success({{"cleared", true}});
	}

	const bool isEval = request.name == command::kScriptEval;
	if (!isEval && request.name != command::kScriptRun)
	{
		return command::CommandResult::Failure(command::CommandErrorCode::InvalidArgument,
		                                      "Unknown command: " + request.name);
	}
	if (!script.IsReady())
	{
		return command::CommandResult::Failure(command::CommandErrorCode::Internal,
		                                      "Scripting is not initialized.");
	}

	// External script commands always execute under the host policy. The CLI
	// cannot choose trusted mode or override the policy.
	const ScriptPolicy policy = preferences.MakeScriptPolicy(projectRoot);
	const ScriptPolicy* policyPtr = &policy;

	std::string code;
	std::string path;
	bool hasPath = false;
	if (isEval)
	{
		if (!args.contains("code") || !args["code"].is_string())
		{
			return command::CommandResult::Failure(command::CommandErrorCode::InvalidArgument,
			                                      "'code' must be a string.");
		}
		code = args["code"].get<std::string>();
	}
	else
	{
		const bool hasCode = args.contains("code");
		hasPath = args.contains("path");
		if (hasCode == hasPath)
		{
			return command::CommandResult::Failure(
				command::CommandErrorCode::InvalidArgument,
				"Pass exactly one of 'code' or 'path'.");
		}

		if (hasCode)
		{
			if (!args["code"].is_string())
			{
				return command::CommandResult::Failure(
					command::CommandErrorCode::InvalidArgument, "'code' must be a string.");
			}
			code = args["code"].get<std::string>();
		}
		else
		{
			if (!args["path"].is_string() || args["path"].get<std::string>().empty())
			{
				return command::CommandResult::Failure(
					command::CommandErrorCode::InvalidArgument,
					"'path' must be a non-empty string.");
			}
			path = args["path"].get<std::string>();
			std::error_code fileError;
			if (!std::filesystem::is_regular_file(path, fileError))
			{
				return command::CommandResult::Failure(
					command::CommandErrorCode::IoError,
					"Script file not found: " + path, {{"path", path}});
			}
		}
	}

	ScriptConsoleBuffer& stream = script.Console();
	std::uint64_t lastSeq = 0;
	if (stream.Size() > 0)
		lastSeq = stream.At(stream.Size() - 1).seq;

	ScriptContext context;
	editor.UpdateScriptContext(context);

	std::string result;
	bool runOk = false;
	if (isEval)
	{
		const std::optional<std::string> evaluated =
			script.EvalStringChecked(code, &context, policyPtr);
		runOk = evaluated.has_value();
		result = evaluated.value_or(std::string{});
	}
	else if (hasPath)
	{
		runOk = script.RunFileChecked(path, &context, policyPtr);
	}
	else
	{
		runOk = script.RunStringChecked(code, &context, policyPtr);
	}

	std::string output;
	std::string scriptError;
	const std::size_t lineCount = stream.Size();
	for (std::size_t i = 0; i < lineCount; ++i)
	{
		const ScriptLine line = stream.At(i);
		if (line.seq <= lastSeq)
			continue;
		if (line.kind == ScriptLineKind::Error)
			AppendLimited(scriptError, line.text, kMaxScriptOutput);
		else if ((line.kind == ScriptLineKind::Output
		          || (line.kind == ScriptLineKind::Result && !isEval)))
			AppendLimited(output, line.text, kMaxScriptOutput);
	}

	if (isEval && result.size() > kMaxScriptOutput)
	{
		result.resize(kMaxScriptOutput);
		result += "\n[truncated]\n";
	}

	if (!runOk)
	{
		if (script.LastRunStatus() == ScriptRunStatus::SandboxViolation)
		{
			const std::string message = script.LastRunMessage().empty()
				? "The script was refused by its sandbox policy."
				: script.LastRunMessage();
			return command::CommandResult::Failure(
				command::CommandErrorCode::ScriptSandboxViolation, message,
				{{"output", output}, {"error", scriptError}, {"reason", "sandbox_violation"}});
		}
		if (script.LastRunStatus() == ScriptRunStatus::Timeout)
		{
			return command::CommandResult::Failure(
				command::CommandErrorCode::ScriptError,
				"Script exceeded its wall-clock limit.",
				{{"output", output}, {"error", scriptError}, {"reason", "timeout"}});
		}

		const std::string message =
			!scriptError.empty()
				? scriptError
				: (!script.LastRunMessage().empty()
				       ? script.LastRunMessage()
				       : std::string("The script raised an exception."));
		return command::CommandResult::Failure(
			command::CommandErrorCode::ScriptError, message,
			{{"output", output}, {"error", scriptError}});
	}
	if (isEval)
	{
		return command::CommandResult::Success(
			{{"result", result}, {"output", output}, {"stderr", scriptError}});
	}
	return command::CommandResult::Success({{"output", output}, {"stderr", scriptError}});
}

void ApplicationCore::UpdateScriptReloadRoots()
{
	if (!m_script->IsReady())
	{
		// Startup order: both roots load the project before Python starts, so the
		// document operations above cannot set roots yet. InitializeScripting()
		// calls this again once the interpreter is ready.
		return;
	}

	std::vector<std::string> roots;
	std::error_code error;
	std::filesystem::path directory;
	if (!m_projectPath.empty())
	{
		directory = std::filesystem::path(m_projectPath).parent_path();
	}
	if (directory.empty())
	{
		directory = std::filesystem::current_path(error);
	}
	if (!directory.empty())
	{
		// Python receives UTF-8; generic separators keep the root comparable on
		// Windows, where path::string() would be the ANSI code page.
		const std::u8string utf8 = directory.generic_u8string();
		roots.emplace_back(reinterpret_cast<const char*>(utf8.data()), utf8.size());
	}

	m_script->SetReloadRoots(roots);
	NEURUS_LOG("[ApplicationCore] script reload roots: "
	           << (roots.empty() ? std::string("(none)") : roots.front()));
}

std::string ApplicationCore::ScriptProjectRoot() const
{	std::filesystem::path root;
	if (!m_projectPath.empty())
	{
		root = std::filesystem::path(m_projectPath).parent_path();
	}
	if (root.empty())
	{
		std::error_code error;
		root = std::filesystem::current_path(error);
		if (error)
		{
			NEURUS_ERR("[ApplicationCore] cannot resolve the working directory for the "
			           "script sandbox: " << error.message());
			return {};
		}
	}

	// Python receives UTF-8; do not rely on path::string() (ANSI on MSVC).
	const std::u8string utf8 = root.u8string();
	return std::string(utf8.begin(), utf8.end());
}

} // namespace neurus
