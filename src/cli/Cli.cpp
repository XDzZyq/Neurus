#include "cli/CliMain.hpp"

#include "cli/Output.hpp"
#include "cli/SubCommand.hpp"
#include "cli/subcommands/CloseCommand.hpp"
#include "cli/subcommands/HistoryCommand.hpp"
#include "cli/subcommands/ListCommand.hpp"
#include "cli/subcommands/ObjectCommand.hpp"
#include "cli/subcommands/OpenCommand.hpp"
#include "cli/subcommands/ProjectCommand.hpp"
#include "cli/subcommands/RenderCommand.hpp"
#include "cli/subcommands/SceneCommand.hpp"
#include "cli/subcommands/ScriptCommand.hpp"
#include "cli/subcommands/PluginCommand.hpp"
#include "cli/subcommands/SnapshotCommand.hpp"
#include "cli/subcommands/StatusCommand.hpp"
#include "cli/subcommands/UseCommand.hpp"
#include "platform/PlatformSystem.hpp"

#include <CLI/CLI.hpp>

#include <algorithm>
#include <exception>
#include <iomanip>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

namespace neurus::cli
{
namespace
{

OutputFormat parseErrorFormat(const std::vector<std::string>& arguments)
{
	// Parsing may fail before CLI11 assigns any option values. Read the original
	// arguments so a format option after the failure still controls diagnostics.
	// The first valid format preserves global-over-local precedence.
	for (std::size_t i = 1; i < arguments.size(); ++i)
	{
		const auto& argument = arguments[i];
		if (argument == "--") break;
		std::string value;
		if (argument == "--format" && i + 1 < arguments.size())
			value = arguments[++i];
		else if (argument.starts_with("--format="))
			value = argument.substr(9);
		if (value == "json") return OutputFormat::Json;
		if (value == "human") return OutputFormat::Human;
	}
	return OutputFormat::Human;
}

std::string welcomeText(const CLI::App& app)
{
	std::ostringstream text;
	// Two character columns per tile keep the inverted logo square in a terminal.
	text << "\n"
		"    ░░▒▒▓▓██    N E U R U S\n"
		"  ░░  ░░▒▒▓▓    Real-time renderer\n"
		"  ▒▒░░  ░░▒▒\n"
		"  ▓▓▒▒░░  ░░    neurus <command> [options]\n"
		"  ██▓▓▒▒░░      Start a session: neurus open\n"
		"\n  Commands\n\n";
	for (const auto* command : app.get_subcommands([](const CLI::App*) { return true; }))
		text << "  " << std::left << std::setw(12) << command->get_name()
			<< command->get_description() << '\n';
	text << "\n  Help        neurus <command> --help\n"
		"  Options     neurus --help\n"
		"  Version     neurus --version\n\n";
	return text.str();
}

} // namespace

int RunCli(const std::vector<std::string>& arguments)
{
	if (const auto pluginExit = RunPluginCommand(arguments))
		return *pluginExit;
	CLI::App app{"Neurus command-line session control"};
	app.name(arguments.empty() ? "neurus" : arguments.front());
	app.set_version_flag("--version", "0.1.0");
	std::string globalFormat;
	AddFormatOption(app, globalFormat);
	std::string globalSession;
	AddSessionOption(app, globalSession);
	app.require_subcommand(1);

	std::vector<std::unique_ptr<SubCommand>> commands;
	commands.push_back(std::make_unique<OpenCommand>());
	commands.push_back(std::make_unique<CloseCommand>());
	commands.push_back(std::make_unique<StatusCommand>());
	commands.push_back(std::make_unique<ListCommand>());
	commands.push_back(std::make_unique<ProjectCommand>());
	commands.push_back(std::make_unique<SceneCommand>());
	commands.push_back(std::make_unique<ObjectCommand>());
	commands.push_back(std::make_unique<RenderCommand>());
	commands.push_back(std::make_unique<HistoryCommand>());
	commands.push_back(std::make_unique<ScriptCommand>());
	commands.push_back(std::make_unique<PluginsCommand>());
	commands.push_back(std::make_unique<SnapshotCommand>());
	commands.push_back(std::make_unique<UseCommand>());
	const GlobalOptions globals{globalFormat, globalSession};
	try
	{
		for (auto& command : commands)
			command->Register(app, globals);
		// The singular family keeps the tokens after `--` opaque and is parsed
		// before CLI11; register its description for root help and welcome text.
		app.add_subcommand("plugin", "Invoke an installed plugin contribution.");

		if (arguments.size() <= 1)
		{
			if (!platform::WriteUtf8(stdout, welcomeText(app)))
			{
				std::cerr << "neurus: failed to write welcome output\n";
				return 1;
			}
			return static_cast<int>(CliExit::Ok);
		}
	}
	catch (const std::exception& error)
	{
		std::cerr << "neurus: " << error.what() << '\n';
		return 1;
	}

	try
	{
		// CLI11's vector form expects the arguments reversed and without the
		// program name; the argv form builds exactly this shape internally.
		std::vector<std::string> parseArgs(arguments.begin() + (arguments.empty() ? 0 : 1),
		                                   arguments.end());
		std::reverse(parseArgs.begin(), parseArgs.end());
		app.parse(std::move(parseArgs));
	}
	catch (const CLI::ParseError& error)
	{
		if (error.get_exit_code() != 0 && parseErrorFormat(arguments) == OutputFormat::Json)
		{
			PrintError(OutputFormat::Json, command::CommandErrorCode::InvalidArgument, error.what());
			return static_cast<int>(CliExit::Usage);
		}
		// app.exit() prints the message (or help) and returns CLI11's own code;
		// map every failure onto the documented usage exit code.
		const int code = app.exit(error);
		return code == 0 ? static_cast<int>(CliExit::Ok) : static_cast<int>(CliExit::Usage);
	}

	try
	{
		for (auto& command : commands)
		{
			if (command->Selected())
				return static_cast<int>(command->Execute());
		}
	}
	catch (const std::exception& error)
	{
		std::cerr << "neurus: " << error.what() << '\n';
		return 1;
	}
	catch (...)
	{
		std::cerr << "neurus: unknown failure\n";
		return 1;
	}
	return static_cast<int>(CliExit::Usage);
}

} // namespace neurus::cli
