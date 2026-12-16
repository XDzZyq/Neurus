#pragma once

#include "script/ScriptEngine.hpp"
#include "platform/PlatformProcess.hpp"

#include <filesystem>

namespace neurus::script
{

struct PluginUnitReport
{
	ProcessResult process;
	std::filesystem::path python;
	std::filesystem::path environment;
};

/// Runs declared unit tests in an isolated Python child with the host's package rules.
PluginUnitReport RunPluginUnitTests(const ScriptTestRequest& request,
	const std::filesystem::path& environment, const std::filesystem::path& configuredPython,
	bool staged);

} // namespace neurus::script
