#include "app/Application.hpp"
#include "app/ApplicationCore.hpp"
#include "core/Log.hpp"
#include "plugin/PluginManager.hpp"

namespace neurus
{
void Application::OnPluginAction(const std::string& action, const std::string& nameSpace,
                                 const std::string& value, std::uint64_t generation)
{
	if (action == "invoke_script")
	{
		const auto result = app_core->InvokePluginScript(nameSpace, value, *app_editor, generation);
		if (!result.ok) NEURUS_ERR("[Plugin] " << result.message);
		return;
	}
	if (app_pluginOperation.valid()) return;
	const auto paths = plugin::DefaultPluginPaths();
	app_pluginOperation = std::async(std::launch::async,
		[paths, action, name = nameSpace, source = value] {
			try
			{
				// A worker owns its manager; the live catalog is refreshed only on the main thread.
				plugin::PluginManager manager(paths);
				auto deferIfBusy = [&](plugin::LifecycleResult result) {
					return result.code == "sessions_active" ? manager.Schedule(action, name, source) : result;
				};
				if (action == "install") return deferIfBusy(manager.Install(source));
				if (action == "update") return deferIfBusy(manager.Update(name, source));
				if (action == "enable") return deferIfBusy(manager.Enable(name));
				if (action == "disable") return manager.Disable(name);
				if (action == "uninstall") return manager.Uninstall(name);
				if (action == "validate") return manager.Validate(source);
				if (action == "sync") return deferIfBusy(manager.Sync());
				if (action == "validate_all")
				{
					std::string failures;
					for (const auto& descriptor : manager.Snapshot().plugins)
					{
						auto result = manager.Validate(descriptor.packageRoot);
						if (!result.success)
						{
							failures += descriptor.nameSpace + ": " + result.message + "\n" +
							            result.reportJson + "\n";
						}
					}
					if (!failures.empty())
						return plugin::LifecycleResult{false, "validation_failed", failures, {}};
					return plugin::LifecycleResult{true, "ok", "All installed plugins passed validation", {}};
				}
				return plugin::LifecycleResult{false, "invalid_action", "Unknown plugin action", {}};
			}
			catch (const std::exception& error)
			{
				return plugin::LifecycleResult{false, "operation_failed", error.what(), {}};
			}
		});
}

void Application::RefreshPlugins()
{
	bool completed = false;
	if (app_pluginOperation.valid() &&
	    app_pluginOperation.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
	{
		const auto result = app_pluginOperation.get();
		if (result.success) NEURUS_LOG("[Plugin] " << result.message);
		else NEURUS_ERR("[Plugin] " << result.message << '\n' << result.reportJson);
		completed = true;
	}
	const auto now = std::chrono::steady_clock::now();
	if (completed || now >= app_nextPluginCatalogPoll)
	{
		app_nextPluginCatalogPoll = now + std::chrono::seconds(1);
		try
		{
			if (auto* plugins = app_core->Plugins()) plugins->Refresh();
		}
		catch (const std::exception& error)
		{
			NEURUS_ERR("[Plugin] " << error.what());
		}
	}
}
}
