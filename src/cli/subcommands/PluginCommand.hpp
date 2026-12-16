#pragma once

#include "cli/SubCommand.hpp"

#include <optional>
#include <string>
#include <vector>

namespace neurus::cli
{

/** @brief Handles dynamic plugin CLI forms before CLI11 interprets plugin argv. */
std::optional<int> RunPluginCommand(const std::vector<std::string>& arguments);

/** @brief CLI11-managed installed-plugin lifecycle and discovery family. */
class PluginsCommand final : public SubCommand
{
public:
	void Register(CLI::App& parent, const GlobalOptions& globals) override;
	bool Selected() const override;
	CliExit Execute() override;

private:
	std::string m_action;
	std::string m_nameSpace;
	std::string m_path;
	std::string m_format;
	std::string m_session;
	bool m_staticOnly = false;
};

} // namespace neurus::cli
