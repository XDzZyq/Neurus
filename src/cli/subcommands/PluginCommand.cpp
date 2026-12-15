#include "cli/subcommands/PluginCommand.hpp"

#include "cli/CommandClient.hpp"
#include "cli/Output.hpp"
#include "command/Commands.hpp"
#include "plugin/PluginManager.hpp"

#include <algorithm>
#include <filesystem>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>

namespace neurus::cli
{
namespace
{

int usage(const std::string& message)
{
	std::cerr << "neurus: " << message << '\n';
	return static_cast<int>(CliExit::Usage);
}

std::filesystem::path utf8Path(const std::string& text)
{
	return std::filesystem::path(std::u8string(text.begin(), text.end()));
}

command::Json contributionsJson(const plugin::PluginDescriptor& descriptor)
{
	command::Json contributions = command::Json::array();
	for (const auto& contribution : descriptor.contributions)
	{
		if (contribution.kind != plugin::ContributionKind::Script &&
		    contribution.kind != plugin::ContributionKind::Command) continue;
		contributions.push_back({{"id", contribution.id}, {"label", contribution.label},
			{"kind", contribution.kind == plugin::ContributionKind::Script ? "script" : "command"}});
	}
	return contributions;
}

command::Json exportsJson(const plugin::PluginDescriptor& descriptor)
{
	command::Json exports = command::Json::array();
	for (const auto& entry : descriptor.exports)
	{
		// Preserve UTF-8 path bytes in the wire format on every host platform.
		const auto path = entry.source.generic_u8string();
		exports.push_back({{"id", entry.id}, {"type", entry.type}, {"uid", entry.uid},
			{"source", std::string(path.begin(), path.end())}});
	}
	return exports;
}

void printEntries(const plugin::PluginDescriptor& descriptor)
{
	for (const auto& contribution : descriptor.contributions)
		if (contribution.kind == plugin::ContributionKind::Script ||
		    contribution.kind == plugin::ContributionKind::Command)
			std::cout << "  " << contribution.id << '\t' << contribution.label << '\n';
	for (const auto& entry : descriptor.exports)
	{
		const auto path = entry.source.generic_u8string();
		std::cout << "  " << entry.id << '\t' << entry.type << '\t' << entry.uid << '\t'
		          << std::string(path.begin(), path.end()) << '\n';
	}
}

command::Json descriptorJson(const plugin::PluginDescriptor& descriptor)
{
	return {{"namespace", descriptor.nameSpace}, {"name", descriptor.name},
	        {"display_name", descriptor.displayName}, {"version", descriptor.version},
	        {"generation", descriptor.generation}, {"enabled", descriptor.activeEnabled},
	        {"desired_enabled", descriptor.desiredEnabled},
	        {"pending_restart", descriptor.pendingRestart}, {"diagnostic", descriptor.diagnostic},
	        {"contributions", contributionsJson(descriptor)}, {"exports", exportsJson(descriptor)}};
}

int invoke(const std::vector<std::string>& args)
{
	if (args.size() >= 3 && (args[2] == "--help" || args[2] == "-h"))
	{
		std::cout << "usage: neurus plugin <provider> <command> [--session NAME] "
		             "[--format human|json] [--timeout SECS] -- [argv]\n";
		return 0;
	}
	if (args.size() < 4)
		return usage("usage: neurus plugin <provider> <command> [--session NAME] [--format human|json] -- [argv]");
	const std::string& nameSpace = args[2];
	std::string commandId = args[3];
	const bool script = commandId.rfind("script:", 0) == 0;
	if (script) commandId.erase(0, 7);
	if (commandId.empty()) return usage("Plugin contribution ID cannot be empty.");
	std::string session;
	OutputFormat format = OutputFormat::Human;
	int timeout = 300;
	std::vector<std::string> argv;
	bool pluginArgs = false;
	for (std::size_t i = 4; i < args.size(); ++i)
	{
		const auto& token = args[i];
		if (pluginArgs) { argv.push_back(token); continue; }
		if (token == "--") { pluginArgs = true; continue; }
		if ((token == "--session" || token == "-s") && i + 1 < args.size()) session = args[++i];
		else if (token == "--format" && i + 1 < args.size())
		{
			const auto& value = args[++i];
			if (value != "human" && value != "json") return usage("--format must be human or json.");
			format = value == "json" ? OutputFormat::Json : OutputFormat::Human;
		}
		else if (token == "--timeout" && i + 1 < args.size())
		{
			try
			{
				std::size_t consumed = 0;
				const std::string& value = args[++i];
				timeout = std::stoi(value, &consumed);
				if (consumed != value.size()) return usage("--timeout must be a positive integer.");
			}
			catch (const std::exception&) { return usage("--timeout must be a positive integer."); }
			if (timeout <= 0) return usage("--timeout must be a positive integer.");
		}
		else return usage("Unrecognized plugin host option; pass plugin arguments after --: " + token);
	}
	CliExit exitCode = CliExit::Ok;
	const bool tests = !script && commandId == "test" && argv.empty();
	const auto response = RunSessionCommand(session.empty() ? std::nullopt
		: std::optional<std::string>(session),
		{tests ? command::kPluginTest : command::kPluginInvoke,
			{{"namespace", nameSpace}, {"command", commandId}, {"kind", script ? "script" : "command"},
		                          {"argv", argv}}}, format, exitCode, timeout);
	if (!response) return static_cast<int>(exitCode);
	const auto& details = response->details;
	if (format == OutputFormat::Json)
		std::cout << command::Json{{"ok", true}, {"plugin", details}}.dump(2) << '\n';
	else
	{
		const std::string output = details.value("output", std::string{});
		const std::string error = details.value("stderr", std::string{});
		std::cout << output;
		if (!output.empty() && output.back() != '\n') std::cout << '\n';
		std::cerr << error;
		if (!error.empty() && error.back() != '\n') std::cerr << '\n';
		if (details.contains("result") && !details["result"].is_null())
			std::cout << details["result"].dump(2) << '\n';
	}
	return static_cast<int>(CliExit::Ok);
}

int manage(const std::vector<std::string>& args)
{
	if (args.size() < 3)
		return usage("usage: neurus plugins <list|info|install|update|enable|disable|uninstall|sync|validate> ...");
	if (args[2] == "--help" || args[2] == "-h")
	{
		std::cout << "usage: neurus plugins <install|list|info|enable|disable|update|uninstall|sync|validate> "
		             "[arguments] [--format human|json] [--static-only]\n";
		return 0;
	}
	std::vector<std::string> positional(args.begin(), args.begin() + 2);
	OutputFormat format = OutputFormat::Human;
	bool staticOnly = false;
	for (std::size_t i = 2; i < args.size(); ++i)
	{
		if (args[i] == "--format" && i + 1 < args.size())
		{
			const auto& value = args[++i];
			if (value != "human" && value != "json") return usage("--format must be human or json.");
			format = value == "json" ? OutputFormat::Json : OutputFormat::Human;
		}
		else if (args[i] == "--static-only") staticOnly = true;
		else positional.push_back(args[i]);
	}
	if (positional.size() < 3) return usage("A plugins action is required.");
	try
	{
		plugin::PluginManager manager(plugin::DefaultPluginPaths());
		const std::string& action = positional[2];
		if (staticOnly && action != "validate") return usage("--static-only applies only to validate.");
		if (action == "list" && positional.size() == 3)
		{
			const auto snapshot = manager.Snapshot();
			if (format == OutputFormat::Json)
			{
				command::Json items = command::Json::array();
				for (const auto& item : snapshot.plugins)
					items.push_back(descriptorJson(item));
				std::cout << command::Json{{"ok", true}, {"generation", snapshot.generation},
				                           {"plugins", items}, {"diagnostic", snapshot.diagnostic}}.dump(2) << '\n';
			}
			else for (const auto& item : snapshot.plugins)
			{
				std::cout << item.nameSpace << '\t' << item.version << '\t'
				          << (item.activeEnabled ? "enabled" : "disabled") << '\n';
				if (!item.diagnostic.empty()) std::cout << "  " << item.diagnostic << '\n';
				printEntries(item);
			}
			if (format == OutputFormat::Human && !snapshot.diagnostic.empty())
				std::cout << snapshot.diagnostic << '\n';
			return 0;
		}
		if (action == "info" && positional.size() == 4)
		{
			const auto item = manager.Info(positional[3]);
			if (!item)
			{
				if (format == OutputFormat::Json)
					std::cout << command::Json{{"ok", false}, {"message", "Plugin is not installed."}}.dump(2) << '\n';
				else std::cerr << "Plugin is not installed: " << positional[3] << '\n';
				return 5;
			}
			if (format == OutputFormat::Json)
			{
				auto details = descriptorJson(*item);
				details["ok"] = true;
				std::cout << details.dump(2) << '\n';
			}
			else
			{
				std::cout << item->nameSpace << '\t' << item->name << '\t' << item->version << '\n';
				if (!item->diagnostic.empty()) std::cout << "  " << item->diagnostic << '\n';
				printEntries(*item);
			}
			return 0;
		}
		plugin::LifecycleResult result;
		if (action == "install" && positional.size() == 4) result = manager.Install(utf8Path(positional[3]));
		else if (action == "update" && positional.size() == 5)
			result = manager.Update(positional[3], utf8Path(positional[4]));
		else if (action == "enable" && positional.size() == 4) result = manager.Enable(positional[3]);
		else if (action == "disable" && positional.size() == 4) result = manager.Disable(positional[3]);
		else if (action == "uninstall" && positional.size() == 4) result = manager.Uninstall(positional[3]);
		else if (action == "sync" && positional.size() == 3) result = manager.Sync();
		else if (action == "validate" && positional.size() == 4)
			result = manager.Validate(utf8Path(positional[3]), staticOnly);
		else return usage("Invalid plugins action or arguments.");
		if (format == OutputFormat::Json)
		{
			command::Json report = nullptr;
			if (!result.reportJson.empty())
			{
				try { report = command::Json::parse(result.reportJson); }
				catch (const command::Json::exception&) { report = result.reportJson; }
			}
			std::cout << command::Json{{"ok", result.success}, {"code", result.code},
			                           {"message", result.message}, {"report", report}}.dump(2) << '\n';
		}
		else
		{
			std::ostream& stream = result.success ? std::cout : std::cerr;
			stream << result.message << '\n';
			if (!result.reportJson.empty()) stream << result.reportJson << '\n';
		}
		return result.success ? 0 : 5;
	}
	catch (const std::exception& error)
	{
		if (format == OutputFormat::Json)
			std::cout << command::Json{{"ok", false}, {"message", error.what()}}.dump(2) << '\n';
		else std::cerr << "neurus plugins: " << error.what() << '\n';
		return 5;
	}
}

} // namespace

std::optional<int> RunPluginCommand(const std::vector<std::string>& arguments)
{
	if (arguments.size() < 2) return std::nullopt;
	std::size_t commandIndex = 1;
	std::vector<std::string> globalOptions;
	while (commandIndex + 1 < arguments.size()
	       && (arguments[commandIndex] == "--format" || arguments[commandIndex] == "--session"))
	{
		globalOptions.push_back(arguments[commandIndex++]);
		globalOptions.push_back(arguments[commandIndex++]);
	}
	if (commandIndex >= arguments.size() || arguments[commandIndex] != "plugin")
		return std::nullopt;
	std::vector<std::string> normalized{arguments.front(), arguments[commandIndex]};
	normalized.insert(normalized.end(), arguments.begin() + commandIndex + 1, arguments.end());
	const auto delimiter = std::find(normalized.begin(), normalized.end(), "--");
	normalized.insert(delimiter, globalOptions.begin(), globalOptions.end());
	return invoke(normalized);
}

void PluginsCommand::Register(CLI::App& parent, const GlobalOptions& globals)
{
	SetGlobals(globals);
	m_app = parent.add_subcommand("plugins", "Manage installed plugins.");
	m_app->require_subcommand(1);
	for (const std::string& action : {"install", "list", "info", "enable", "disable",
	                                  "update", "uninstall", "sync", "validate"})
	{
		CLI::App* child = m_app->add_subcommand(action);
		AddFormatOption(*child, m_format);
		if (action == "list" || action == "info") AddSessionOption(*child, m_session);
		if (action == "install" || action == "validate")
			child->add_option("path", m_path)->required();
		if (action == "info" || action == "enable" || action == "disable"
		    || action == "update" || action == "uninstall")
			child->add_option("provider", m_nameSpace)->required();
		if (action == "update") child->add_option("path", m_path)->required();
		if (action == "validate")
			child->add_flag("--static-only", m_staticOnly,
			                "Validate package metadata without resolving dependencies.");
	}
	CLI::App* internal = m_app->add_subcommand("validate-libraries-internal");
	internal->group("");
	AddFormatOption(*internal, m_format);
	AddSessionOption(*internal, m_session);
}

bool PluginsCommand::Selected() const
{
	return m_app != nullptr && m_app->parsed();
}

CliExit PluginsCommand::Execute()
{
	for (const auto* child : m_app->get_subcommands([](const CLI::App*) { return true; }))
		if (child->parsed()) m_action = child->get_name();
	const OutputFormat format = Format(m_format);
	if (m_action == "validate-libraries-internal")
	{
		CliExit exitCode = CliExit::Ok;
		const auto response = RunSessionCommand(SessionName(m_session),
			{command::kPluginValidateLibraries, command::Json::object()}, format, exitCode);
		if (!response) return exitCode;
		if (format == OutputFormat::Json)
			std::cout << command::Json{{"ok", true}, {"validation", response->details}}.dump(2) << '\n';
		else std::cout << response->details.dump(2) << '\n';
		return CliExit::Ok;
	}
	if ((m_action == "list" || m_action == "info") && SessionName(m_session))
	{
		CliExit exitCode = CliExit::Ok;
		const command::CommandRequest request{m_action == "list" ? command::kPluginList
			: command::kPluginInfo,
			m_action == "list" ? command::Json::object()
			: command::Json{{"namespace", m_nameSpace}}};
		const auto response = RunSessionCommand(SessionName(m_session), request,
		                                        format, exitCode);
		if (!response) return exitCode;
		if (format == OutputFormat::Json)
			std::cout << command::Json{{"ok", true}, {"catalog", response->details}}.dump(2) << '\n';
		else std::cout << response->details.dump(2) << '\n';
		return CliExit::Ok;
	}
	std::vector<std::string> args{"neurus", "plugins", m_action};
	if (!m_nameSpace.empty()) args.push_back(m_nameSpace);
	if (!m_path.empty()) args.push_back(m_path);
	if (m_staticOnly) args.push_back("--static-only");
	if (format == OutputFormat::Json) { args.push_back("--format"); args.push_back("json"); }
	return static_cast<CliExit>(manage(args));
}

} // namespace neurus::cli
