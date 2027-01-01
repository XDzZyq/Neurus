#pragma once

#include <QObject>
#include <QMap>
#include <QString>

#include <cstdint>
#include <string>

#include "editor/events/ProjectEvents.hpp"
#include "editor/events/AssetEvents.hpp"
#include "editor/events/OperationEvents.hpp"
#include "editor/events/SceneEvents.hpp"

namespace neurus {

/**
 * @brief Singleton Qt signal bus for UI layer <-> Editor layer communication.
 *
 * Owns signals for window lifecycle, rendering triggers, device status and the
 * UI-driven editor requests (project, import, undo/redo, preferences). These are
 * Qt-dependent by design: the UI layer emits them and the Editor consumes them.
 * For Qt-free typed events, see EventBus.hpp.
 */
class UIEvents : public QObject
{
	Q_OBJECT

public:
	/**
	 * @brief Returns the singleton UIEvents instance.
	 * @note Thread-safe after first call (QML requires main-thread usage for MVP).
	 */
	static UIEvents& instance();

	// Prevent copies
	UIEvents(const UIEvents&) = delete;
	UIEvents& operator=(const UIEvents&) = delete;

	// Q_PROPERTY for QML access
	Q_PROPERTY(QString gpuName READ gpuName WRITE setGPUName NOTIFY gpuNameChanged)

	QString gpuName() const;
	void setGPUName(const QString& name);

signals:
	/** @brief Emitted each frame to trigger rendering. */
	void newFrame();

	/** @brief Emitted when the application window is resized.
	 *  @param width New window width in pixels.
	 *  @param height New window height in pixels. */
	void windowResized(int width, int height);

	/** @brief Emitted when the Vulkan device is lost. */
	void deviceLost();

	/** @brief Emitted by Vulkan validation layers with diagnostic messages.
	 *  @param severity "error", "warning", "info", or "verbose".
	 *  @param message Human-readable validation message. */
	void validationMessage(QString severity, QString message);

	/** @brief Emitted when GPU name changes (e.g., after device selection). */
	void gpuNameChanged();

	// --- UI-driven editor signals ---

	/** @brief Emitted when the viewport widget is recreated with a new native HWND.
	 *  @param newHwnd The new native window handle for Vulkan surface creation. */
	void uiRecreated(quintptr newHwnd);

	// --- Screenshot signals ---

	/** @brief Emitted when a screenshot of the current frame is requested (F12). */
	void screenshotRequested();

	/** @brief Emitted when a full attachment dump is requested (Ctrl+F12). */
	void screenshotAllRequested();

	// --- Project file signals ---

	/** @brief Emitted when a new project is requested (Ctrl+N). */
	void projectNewRequested(const editor::intent::NewProject& e);

	/** @brief Emitted when an existing project file should be opened (Ctrl+O). */
	void projectOpenRequested(const editor::intent::OpenProject& e);

	/** @brief Emitted when the current project should be saved (Ctrl+S). */
	void projectSaveRequested(const editor::intent::SaveProject& e);

	/** @brief Emitted when the current project should be saved to a new path (Ctrl+Shift+S). */
	void projectSaveAsRequested(const editor::intent::SaveProjectAs& e);

	// --- Mesh import signals ---

	/** @brief Emitted when a mesh file is selected for import (Edit -> Add -> Mesh...). */
	void meshImportRequested(const editor::intent::ImportMeshFile& e);

	/** @brief Emitted when the Shader Editor requests the default shader for a mesh. */
	void shaderCreateRequested(const editor::intent::CreateDefaultMeshShader& e);

	/** @brief Emitted when a new camera should be added to the scene (Edit -> Add -> Camera). */
	void cameraAddRequested(const editor::intent::AddDefaultCamera& e);

	/** @brief Emitted when a new light should be added to the scene (Edit -> Add -> Light). */
	void lightAddRequested(const editor::intent::AddPointLight& e);

	/** @brief Emitted when a new sun light should be added to the scene. */
	void sunLightAddRequested(const editor::intent::AddSunLight& e);

	/** @brief Emitted when a rectangular area light should be added. */
	void areaLightAddRequested(const editor::intent::AddAreaLight& e);
	/** @brief Emitted when a new spot light should be added to the scene. */
	void spotLightAddRequested(const editor::intent::AddSpotLight& e);

	// --- Undo/redo signals ---

	/** @brief Emitted when the user requests undo (Edit -> Undo / Ctrl+Z). */
	void undoRequested(const editor::intent::Undo& e);

	/** @brief Emitted when the user requests redo (Edit -> Redo / Ctrl+Shift+Z). */
	void redoRequested(const editor::intent::Redo& e);

	// --- Script signals ---

	/** @brief Emitted when the Script Console requests a snippet run. */
	void runScriptRequested(const QString& code);

	/** @brief Emitted when the Script Console requests a script file run. */
	void runScriptFileRequested(const QString& path);

	/** @brief Lifecycle or contribution request from plugin UI. */
	void pluginActionRequested(const std::string& action, const std::string& nameSpace,
	                           const std::string& value, std::uint64_t generation);

	// --- Preferences signals ---

	/** @brief Emitted when the user picks a new UI language in Preferences.
	 *  @param language Language code, e.g. "en", "zh_CN". */
	void languageChangeRequested(const QString& language);

	/** @brief Emitted when the user picks a new render-loop target FPS.
	 *  @param fps Frames per second (0 = unlimited). */
	void targetFpsChangeRequested(int fps);

	/** @brief Apply the selected neural backend, stored as auto, cpu or cuda. */
	void neuralBackendChangeRequested(const QString& backend);

	/** @brief Query CUDA availability when Preferences opens. */
	void neuralBackendAvailabilityRequested();

	/** @brief Emitted when the user picks auto, light or dark appearance. */
	void themeChangeRequested(const QString& theme);

	/** @brief Emitted when the user changes the reduced-motion preference. */
	void reducedMotionChangeRequested(bool reducedMotion);
	void styleColorsChangeRequested(const QString& scheme, const QMap<QString, QString>& colors);

	/**
	 * @brief Emitted when the Script Sandbox or Script Preload fields change.
	 * @param readRoots Semicolon-separated sandbox read roots.
	 * @param writeRoots Semicolon-separated sandbox write roots.
	 * @param blockedModules Semicolon-separated module names.
	 * @param preload Comma- or semicolon-separated startup packages.
	 * @param allowNetwork Sandboxed runs may open sockets.
	 * @param allowSubprocess Sandboxed runs may create processes.
	 * @param allowCtypes Sandboxed runs may use ctypes.
	 * @param timeLimitSeconds Wall-clock limit; 0 = unlimited.
	 * @param memoryLimitMb Address-space limit; 0 = unlimited.
	 */
	void scriptPreferencesChangeRequested(const QString& readRoots,
	                                      const QString& writeRoots,
	                                      const QString& blockedModules,
	                                      const QString& preload,
	                                      bool allowNetwork,
	                                      bool allowSubprocess,
	                                      bool allowCtypes,
	                                      int timeLimitSeconds,
	                                      int memoryLimitMb);

public:
	/** @brief Convenience emitter for screenshotRequested. */
	void requestScreenshot() { emit screenshotRequested(); }

	/** @brief Convenience emitter for screenshotAllRequested. */
	void requestScreenshotAll() { emit screenshotAllRequested(); }

	// --- Project file convenience methods ---

	void requestProjectNew() { emit projectNewRequested(editor::intent::NewProject{}); }
	void requestProjectOpen(const QString& path) { emit projectOpenRequested(editor::intent::OpenProject{path.toStdString()}); }
	void requestProjectSave() { emit projectSaveRequested(editor::intent::SaveProject{}); }
	void requestProjectSaveAs(const QString& path) { emit projectSaveAsRequested(editor::intent::SaveProjectAs{path.toStdString()}); }

	// --- Mesh import convenience method ---

	void requestMeshImport(const QString& path) { emit meshImportRequested(editor::intent::ImportMeshFile{path.toStdString()}); }
	void requestShaderCreate(int objectUid) { emit shaderCreateRequested(editor::intent::CreateDefaultMeshShader{objectUid}); }

	void requestCameraAdd() { emit cameraAddRequested(editor::intent::AddDefaultCamera{}); }
	void requestLightAdd() { emit lightAddRequested(editor::intent::AddPointLight{}); }
	void requestSunLightAdd() { emit sunLightAddRequested(editor::intent::AddSunLight{}); }
	void requestAreaLightAdd() { emit areaLightAddRequested(editor::intent::AddAreaLight{}); }
	void requestSpotLightAdd() { emit spotLightAddRequested(editor::intent::AddSpotLight{}); }

	void requestUndo() { emit undoRequested(editor::intent::Undo{}); }
	void requestRedo() { emit redoRequested(editor::intent::Redo{}); }

	void requestRunScript(const QString& code) { emit runScriptRequested(code); }
	void requestRunScriptFile(const QString& path) { emit runScriptFileRequested(path); }
	void requestPluginAction(const std::string& action, const std::string& nameSpace,
	                        const std::string& value, std::uint64_t generation)
	{
		emit pluginActionRequested(action, nameSpace, value, generation);
	}

	void requestLanguageChange(const QString& language) { emit languageChangeRequested(language); }
	void requestTargetFps(int fps) { emit targetFpsChangeRequested(fps); }
	void requestNeuralBackend(const QString& backend) { emit neuralBackendChangeRequested(backend); }
	void requestNeuralBackendAvailability() { emit neuralBackendAvailabilityRequested(); }
	void requestThemeChange(const QString& theme) { emit themeChangeRequested(theme); }
	void requestReducedMotion(bool reducedMotion) { emit reducedMotionChangeRequested(reducedMotion); }
	void requestStyleColors(const QString& scheme, const QMap<QString, QString>& colors)
	{
		emit styleColorsChangeRequested(scheme, colors);
	}
	void requestScriptPreferences(const QString& readRoots, const QString& writeRoots,
	                              const QString& blockedModules, const QString& preload,
	                              bool allowNetwork, bool allowSubprocess, bool allowCtypes,
	                              int timeLimitSeconds, int memoryLimitMb)
	{
		emit scriptPreferencesChangeRequested(readRoots, writeRoots, blockedModules, preload,
		                                      allowNetwork, allowSubprocess, allowCtypes,
		                                      timeLimitSeconds, memoryLimitMb);
	}

	void requestUIRecreation(quintptr newHwnd) { emit uiRecreated(newHwnd); }

private:
	UIEvents() = default;

	QString evt_gpuName;
};

} // namespace neurus
