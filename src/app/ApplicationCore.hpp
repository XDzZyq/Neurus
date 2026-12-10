#pragma once

#include "command/CommandTypes.hpp"

#include <filesystem>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace neurus
{

class BuiltInRenderData;
class Editor;
struct Preferences;
class ScriptEngine;
struct ScriptContext;
namespace project { struct PreparedPassTemplate; struct PreparedGraphTemplate; }
namespace plugin { class PluginManager; struct PluginPaths; }

/**
 * @brief Behaviour both composition roots share.
 *
 * The Qt and headless applications share preferences, the script engine, the
 * open project and the CPU render defaults. This class owns that state and the
 * operations that act on it, so the CLI sees one implementation on every platform:
 *
 *   - application: ApplicationCore + QApplication + UIManager + surface + Qt signals
 *   - headless:    ApplicationCore + offscreen target + the session loop
 *
 * It is composition, not a base class: each root owns one instance and keeps its
 * own Editor, renderer and event loop. Nothing here touches Qt, the UI or Vulkan.
 */
class ApplicationCore
{
public:
	ApplicationCore();
	~ApplicationCore();

	ApplicationCore(const ApplicationCore&) = delete;
	ApplicationCore& operator=(const ApplicationCore&) = delete;

	/**
	 * @brief Loads the persisted preferences, moving a corrupt file aside.
	 *
	 * A missing file is not an error; the defaults apply.
	 */
	void LoadPreferences();

	/** @brief The CPU defaults shared by the Editor and renderer in this application. */
	const std::shared_ptr<const BuiltInRenderData>& RenderDefaults() const { return m_renderDefaults; }

	Preferences& Prefs() { return *m_preferences; }
	const Preferences& Prefs() const { return *m_preferences; }

	ScriptEngine& Script() { return *m_script; }
	const ScriptEngine& Script() const { return *m_script; }

	/**
	 * @brief Wires the engine to @p editor and starts the interpreter.
	 *
	 * Scripted mutations go through the editor's own event queue, so a script
	 * write is applied by the same controller as the equivalent panel edit.
	 *
	 * @param preload Packages imported before the first frame.
	 * @return False when the interpreter is not ready; @p preload is then skipped.
	 */
	bool InitializeScripting(Editor& editor, const std::vector<std::string>& preload);

	/**
	 * @brief Empties @p editor and loads the default content into it.
	 * @param objPath Mesh the default scene is built around.
	 */
	bool CreateDefaultDocument(Editor& editor, const std::filesystem::path& objPath,
	                           std::string& error);

	/**
	 * @brief Empties @p editor and loads a project file into it.
	 *
	 * A failure leaves the editor empty (BeginLoad already dropped the previous
	 * document), so the caller decides whether to restore default content.
	 * On success the project path becomes the script sandbox root.
	 */
	bool LoadProject(const std::filesystem::path& path, Editor& editor,
	                 std::string& uiLayout, std::string& error);

	/**
	 * @brief Saves @p editor to @p path and clears the dirty flag.
	 * @param uiLayout Opaque UI layout blob; empty for a headless caller.
	 */
	bool SaveProject(const std::filesystem::path& path, Editor& editor,
	                 const std::string& uiLayout, std::string& error);

	/**
	 * @brief Runs one `script.*` command against @p editor.
	 *
	 * External commands always execute under the host sandbox policy; the CLI
	 * cannot choose trusted mode.
	 */
	command::CommandResult ExecuteScript(const command::CommandRequest& request, Editor& editor);

	/** @brief Install the owned plugin catalog before scripting and menu registration. */
	void InitializePlugins(const plugin::PluginPaths& paths);
	plugin::PluginManager* Plugins() { return m_plugins.get(); }
	const plugin::PluginManager* Plugins() const { return m_plugins.get(); }
	/// Resolve and decode immutable template data before it crosses into Editor.
	std::shared_ptr<const project::PreparedPassTemplate> PreparePassTemplate(
		std::string_view qualifiedId, std::uint64_t catalogGeneration = 0);
	std::shared_ptr<const project::PreparedGraphTemplate> PrepareGraphTemplate(
		std::string_view qualifiedId, std::uint64_t catalogGeneration = 0);

	/** @brief Invoke a menu contribution with the trusted host UI policy. */
	command::CommandResult InvokePluginScript(const std::string& nameSpace,
	                                         const std::string& scriptId, Editor& editor,
	                                         std::uint64_t generation = 0);
	/** @brief Execute plugin invocation or descriptor discovery on the main thread. */
	command::CommandResult ExecutePluginCommand(const command::CommandRequest& request,
	                                           Editor& editor);

	/**
	 * @brief Points the engine's reload watcher at the open project's directory.
	 *
	 * Called after every document transition (load, new, save-as) and once the
	 * interpreter is ready, so project-local modules are reload roots in both
	 * composition roots. A no-op when the interpreter is not initialized.
	 */
	void UpdateScriptReloadRoots();

	const std::string& ProjectPath() const { return m_projectPath; }
	void SetProjectPath(std::string path) { m_projectPath = std::move(path); }

	const std::string& SessionName() const { return m_sessionName; }
	void SetSessionName(std::string name) { m_sessionName = std::move(name); }

private:
	void InstallTemplateSources(ScriptContext& context);
	/// Directory the script sandbox roots default to: the project directory.
	std::string ScriptProjectRoot() const;

	std::shared_ptr<const BuiltInRenderData> m_renderDefaults;
	std::unique_ptr<Preferences> m_preferences;
	std::unique_ptr<ScriptEngine> m_script;
	std::unique_ptr<plugin::PluginManager> m_plugins;
	std::string m_projectPath;
	std::string m_sessionName;
};

} // namespace neurus
