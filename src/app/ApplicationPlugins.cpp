#include "app/Application.hpp"
#include "app/ApplicationCore.hpp"
#include "core/Log.hpp"
#include "plugin/PluginManager.hpp"

namespace neurus
{
void Application::OnPluginAction(const QString& action, const QString& nameSpace, const QString& path)
{
	if (app_pluginTask.valid()) return;
	app_mainWindow->SetPluginActivity(true, {});
	const auto paths = plugin::DefaultPluginPaths();
	app_pluginTask = std::async(std::launch::async,
		[paths, action = action.toStdString(), name = nameSpace.toStdString(), source = path.toStdString()] {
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
	if (app_pluginTask.valid() && app_pluginTask.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
	{
		const auto result = app_pluginTask.get();
		app_mainWindow->SetPluginActivity(false, QString::fromStdString(result.message + "\n" + result.reportJson));
		completed = true;
	}
	const auto now = std::chrono::steady_clock::now();
	if (completed || now - app_pluginRefresh > std::chrono::seconds(1))
	{
		app_pluginRefresh = now;
		try
		{
			if (auto* plugins = app_core->Plugins()) plugins->Refresh();
		}
		catch (const std::exception& error)
		{
			app_mainWindow->SetPluginActivity(false, QString::fromUtf8(error.what()));
		}
	}
}
}
