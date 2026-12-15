#include "command/CommandDescriptor.hpp"

#include <utility>

namespace neurus::command
{

CommandCatalog::CommandCatalog(std::vector<CommandDescriptor> descriptors)
	: cmd_descriptors(std::move(descriptors))
{
}

const CommandDescriptor* CommandCatalog::Find(std::string_view name) const
{
	for (const auto& descriptor : cmd_descriptors)
	{
		if (descriptor.name == name)
			return &descriptor;
	}
	return nullptr;
}

const std::vector<CommandDescriptor>& CommandCatalog::All() const
{
	return cmd_descriptors;
}

CommandCatalog MakeCommandCatalog()
{
	return CommandCatalog({
		CommandDescriptor{"session.status", "Report the running session state.", false, false, {}},
		CommandDescriptor{"session.close", "Close the running session.", true, true, {}},
		CommandDescriptor{"project.info", "Report the current project document.", false, false, {}},
		CommandDescriptor{"project.new", "Replace the document with a new scene.", true, false, {}},
		CommandDescriptor{"project.open", "Load a project file.", true, false, {"path"}},
		CommandDescriptor{"project.save", "Save the project to its path or a new path.", true, false, {}},
		CommandDescriptor{"scene.list", "List scene objects, optionally by type.", false, false, {}},
		CommandDescriptor{"scene.info", "Report scene counts and selection.", false, false, {}},
		CommandDescriptor{"object.get", "Report one scene object.", false, false, {}},
		CommandDescriptor{"object.set", "Change properties of one scene object.", true, false, {}},
		CommandDescriptor{"object.load", "Load a mesh file into the scene.", true, false, {"path"}},
		CommandDescriptor{"object.add", "Create an object in the scene.", true, false, {"type"}},
		CommandDescriptor{"object.duplicate", "Duplicate a scene object.", true, false, {}},
		CommandDescriptor{"object.delete", "Remove one or more scene objects.", true, false, {}},
		CommandDescriptor{"render.graph.status", "Inspect the active render graph.", false, false, {}},
		CommandDescriptor{"render.get", "Report the render configuration.", false, false, {}},
		CommandDescriptor{"render.set", "Change render configuration values.", true, false, {}},
		CommandDescriptor{"history.get", "Report the undo/redo history.", false, false, {}},
		CommandDescriptor{"history.undo", "Undo the most recent edit.", true, false, {}},
		CommandDescriptor{"history.redo", "Redo the most recently undone edit.", true, false, {}},
		CommandDescriptor{"script.run", "Run a Python snippet or file.", true, true, {}},
		CommandDescriptor{"script.eval", "Evaluate a Python expression.", true, true, {"code"}},
		CommandDescriptor{"script.info", "Report scripting readiness and versions.", false, false, {}},
		CommandDescriptor{"script.console", "Report captured script console lines.", false, false, {}},
		CommandDescriptor{"script.clear", "Clear the script console.", true, false, {}},
		CommandDescriptor{"plugin.invoke", "Invoke an installed plugin command.", true, true,
		                  {"namespace", "command", "argv"}},
		CommandDescriptor{"plugin.list", "List installed plugin descriptors.", false, false, {}},
		CommandDescriptor{"plugin.info", "Describe an installed plugin.", false, false,
		                  {"namespace"}},
		CommandDescriptor{"plugin.test", "Run an installed plugin's declared tests.", true, true,
		                  {"namespace"}},
		CommandDescriptor{"plugin.validate_libraries", "Validate staged plugin libraries.", false, false, {}},
		CommandDescriptor{"snapshot.capture", "Capture the viewport or all attachments.", true, false, {"path"}},
	});
}

} // namespace neurus::command
