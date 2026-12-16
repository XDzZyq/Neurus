#pragma once

#include "command/CommandTypes.hpp"

namespace neurus::command
{

/** @brief Main-thread plugin command and discovery boundary. */
class IPluginCommands
{
public:
	virtual ~IPluginCommands() = default;
	virtual CommandResult Execute(const CommandRequest& request) = 0;
};

} // namespace neurus::command
