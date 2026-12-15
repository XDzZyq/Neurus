#pragma once

#include <string_view>

namespace neurus::command
{

// --- Session lifecycle ---
inline constexpr const char* kSessionStatus = "session.status";
inline constexpr const char* kSessionClose = "session.close";
inline constexpr const char* kSessionHello = "session.hello";

// --- Project document ---
inline constexpr const char* kProjectInfo = "project.info";
inline constexpr const char* kProjectNew = "project.new";
inline constexpr const char* kProjectOpen = "project.open";
inline constexpr const char* kProjectSave = "project.save";

// --- Scene ---
inline constexpr const char* kSceneList = "scene.list";
inline constexpr const char* kSceneInfo = "scene.info";

// --- Objects ---
inline constexpr const char* kObjectGet = "object.get";
inline constexpr const char* kObjectSet = "object.set";
inline constexpr const char* kObjectLoad = "object.load";
inline constexpr const char* kObjectAdd = "object.add";
inline constexpr const char* kObjectDuplicate = "object.duplicate";
inline constexpr const char* kObjectDelete = "object.delete";

// --- Render settings ---
inline constexpr const char* kRenderGraphStatus = "render.graph.status";
inline constexpr const char* kRenderGet = "render.get";
inline constexpr const char* kRenderSet = "render.set";

// --- Undo history ---
inline constexpr const char* kHistoryGet = "history.get";
inline constexpr const char* kHistoryUndo = "history.undo";
inline constexpr const char* kHistoryRedo = "history.redo";

// --- Scripting ---
inline constexpr const char* kScriptRun = "script.run";
inline constexpr const char* kScriptEval = "script.eval";
inline constexpr const char* kScriptInfo = "script.info";
inline constexpr const char* kScriptConsole = "script.console";
inline constexpr const char* kScriptClear = "script.clear";

// --- Installed plugins ---
inline constexpr const char* kPluginInvoke = "plugin.invoke";
inline constexpr const char* kPluginList = "plugin.list";
inline constexpr const char* kPluginInfo = "plugin.info";
inline constexpr const char* kPluginTest = "plugin.test";
// Internal action used only by the staged installer; not a public plugin CLI action.
inline constexpr const char* kPluginValidateLibraries = "plugin.validate_libraries";

// --- Snapshots ---
inline constexpr const char* kSnapshotCapture = "snapshot.capture";

/**
 * @brief True for commands implemented by the editor-side adapter.
 *
 * The command core routes by family prefix so a new editor command only needs
 * an entry here and in the catalog, not another branch in the session executor.
 */
inline bool IsEditorCommand(std::string_view name)
{
	return name.rfind("scene.", 0) == 0 || name.rfind("object.", 0) == 0
		|| name.rfind("render.", 0) == 0 || name.rfind("history.", 0) == 0;
}

} // namespace neurus::command
