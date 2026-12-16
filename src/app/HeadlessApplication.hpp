#pragma once

#include "AppArgs.hpp"

#include "command/IScriptCommands.hpp"
#include "command/IPluginCommands.hpp"
#include "command/ISessionState.hpp"
#include "command/ISnapshotCommands.hpp"

#include <chrono>
#include <memory>
#include <string>
#include <vector>

namespace neurus
{

class ApplicationCore;
class DeferredRenderer;
class Editor;
class EditorCommandAdapter;
class RenderThread;
class SessionServer;
class UploadManager;
class VulkanContext;

/**
 * @brief Qt-free application: a windowless renderer driven by the command CLI.
 *
 * Owns the same object graph the Qt application does, minus the UI, the window
 * surface and the swapchain: an ApplicationCore (preferences, script engine,
 * open project), a headless Vulkan context, the deferred renderer on an
 * offscreen target, the editor, the render thread and the session server.
 * It exposes no window and renders only when a command asks for an image, but
 * it keeps publishing frames so a capture always sees converged output.
 *
 * Command surface: `session.*`, `project.*`, `scene.*`, `object.*`, `render.*`,
 * `history.*`, `script.*` and `snapshot.*` behave exactly as in the GUI.
 */
class HeadlessApplication final : public command::ISessionState,
	                              public command::IPluginCommands,
                                  public command::IScriptCommands,
                                  public command::ISnapshotCommands
{
public:
	/**
	 * @param arguments Raw command line, including the program name.
	 */
	explicit HeadlessApplication(std::vector<std::string> arguments);
	~HeadlessApplication() override;

	HeadlessApplication(const HeadlessApplication&) = delete;
	HeadlessApplication& operator=(const HeadlessApplication&) = delete;

	/** @brief Runs until the session closes, a signal arrives, or startup fails. */
	int Run();

	// --- command::ISessionState ---
	int Pid() const override;
	std::string SessionName() const override;
	std::string ProjectPath() const override;
	bool IsDirty() const override;
	bool Save(std::string& error) override;
	bool SaveAs(const std::string& path, std::string& error) override;
	bool NewProject(bool force, std::string& error) override;
	bool OpenProject(const std::string& path, bool force, std::string& error) override;
	int SceneObjectCount() const override;
	std::int64_t UptimeSeconds() const override;
	std::string AppVersion() const override;

	// --- command::ISnapshotCommands ---
	command::CommandResult Capture(const std::string& path, bool all) override;

	// --- command::IScriptCommands ---
	command::CommandResult Execute(const command::CommandRequest& request) override;

private:
	AppArgs                     app_args;
	std::chrono::steady_clock::time_point app_startTime;

	// Declared so destruction runs in dependency order (reverse of this list):
	// the render thread joins before the renderer, the renderer before the
	// upload manager. app_core comes after the editor because it owns the script
	// engine, which borrows the editor's event queue and script context: the
	// engine must be finalized before the editor, so it must be declared later.
	std::unique_ptr<VulkanContext>        app_vkContext;
	std::unique_ptr<Editor>               app_editor;
	std::unique_ptr<EditorCommandAdapter> app_commands;
	std::unique_ptr<ApplicationCore>      app_core;
	std::unique_ptr<SessionServer>        app_session;
	std::unique_ptr<UploadManager>        app_uploader;
	std::unique_ptr<DeferredRenderer>     app_renderer;
	std::unique_ptr<RenderThread>         app_renderThread;
};

} // namespace neurus
