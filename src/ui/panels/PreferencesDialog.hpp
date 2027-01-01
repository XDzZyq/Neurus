/**
 * @file PreferencesDialog.hpp
 * @brief Preferences dialog — app-level settings with instant, live apply.
 *
 * Opened from File > Preferences... (Ctrl+,). All changes apply immediately -
 * picking a language retranslates the entire UI on the spot, picking a target
 * FPS updates the render loop - so there is no OK/Cancel flow, only Close.
 * Every mutation is emitted as a signal, so the consumer applies and persists
 * the change.
 */

#pragma once

#include <QDialog>
#include <QMap>

#include <vector>

#include "ui/panels/ScriptPreferences.hpp"

class QCheckBox;
class QComboBox;
class QGroupBox;
class QLabel;
class QLineEdit;
class QPushButton;
class QSpinBox;
class QTabWidget;
class QColor;

namespace neurus {

class ColorButton;
class PluginPreferences;
struct UIContext;

class PreferencesDialog : public QDialog
{
	Q_OBJECT

public:
	/**
	 * @brief Constructs the dialog with the current preference values.
	 * @param language        Active language code ("en", "zh_CN").
	 * @param targetFps       Render-loop target FPS (0 = unlimited).
	 * @param script          Script sandbox and preload values.
	 * @param preferencesPath Path of the preferences file, shown read-only.
	 * @param parent Parent widget.
	 */
	explicit PreferencesDialog(const QString& language, int targetFps,
	                           const ScriptPreferencesUi& script,
	                           const QString& preferencesPath,
	                           QWidget* parent = nullptr);

	/** @brief Re-applies every text in the active language. */
	void Retranslate();

	/**
	 * @brief Re-seeds the controls from the current values (no signals).
	 * @param language  Active language code.
	 * @param targetFps Render-loop target FPS.
	 * @param script    Script sandbox and preload values.
	 */
	void SyncFrom(const QString& language, int targetFps,
	              const ScriptPreferencesUi& script);

	/** @brief Re-seeds appearance controls without emitting preference changes. */
	void SyncAppearance(const QString& theme, bool reducedMotion);

	/** @brief Re-seed neural execution and current CUDA availability silently. */
	void SyncNeuralBackend(const QString& backend, bool cudaAvailable);

	/** @brief Re-seeds one scheme's color overrides without emitting changes. */
	void SyncStyleColors(const QString& scheme, const QMap<QString, QString>& colors);

	/// @return The script values currently shown in the dialog.
	ScriptPreferencesUi ScriptPreferences() const;
	PluginPreferences* PluginsPage() const { return m_plugins; }
	/** @brief Refreshes frame-scoped application pages. */
	void Refresh(const UIContext& ctx);

signals:
	/** @brief Emitted when the user picks a language (code, e.g. "zh_CN"). */
	void languageChangeRequested(const QString& language);

	/** @brief Emitted when the user picks a target FPS (0 = unlimited). */
	void targetFpsChangeRequested(int fps);

	/** @brief Emitted when Automatic, CPU or CUDA execution is chosen. */
	void neuralBackendChangeRequested(const QString& backend);

	/** @brief Emitted when the user selects auto, light or dark appearance. */
	void themeChangeRequested(const QString& theme);

	/** @brief Emitted when the user changes the reduced-motion preference. */
	void reducedMotionChangeRequested(bool reducedMotion);

	/** @brief Applies color overrides to light or dark without changing the active theme. */
	void styleColorsChangeRequested(const QString& scheme, const QMap<QString, QString>& colors);

	/** @brief Emitted when any Script Sandbox or Script Preload field changes. */
	void scriptPreferencesChanged();

private:
	QWidget* BuildCommonTab();
	QWidget* BuildScriptingTab();
	QWidget* BuildNeuralTab();
	QWidget* BuildStyleTab();
	void RefreshNeuralStatus();
	void RefreshStyleColors();
	void ApplyStyleColor(const QString& key, const QColor& color);
	void OnLanguageChanged(int index);
	void OnTargetFpsChanged(int index);
	void OnResetDefaults();
	void OnScriptFieldChanged();

	QString m_language;         ///< Last seeded language code.
	int     m_targetFps = 60;   ///< Last seeded target FPS.
	QString m_preferencesPath;  ///< ~/.neurus/preferences.json (display only).
	bool    m_syncing = false;  ///< True while SyncFrom suppresses change signals.
	QTabWidget* m_tabs = nullptr;
	PluginPreferences* m_plugins = nullptr;
	QGroupBox* m_appearanceGroup = nullptr;
	QGroupBox* m_neuralGroup = nullptr;
	QComboBox* m_neuralBackendCombo = nullptr;
	QLabel* m_neuralBackendLabel = nullptr;
	QLabel* m_neuralHint = nullptr;
	QLabel* m_neuralStatus = nullptr;
	bool m_cudaAvailable = false;
	QGroupBox* m_colorsGroup = nullptr;
	QLabel* m_paletteLabel = nullptr;
	QLabel* m_colorHint = nullptr;
	QLabel* m_applyHint = nullptr;
	QComboBox* m_paletteCombo = nullptr;
	QPushButton* m_resetColorsBtn = nullptr;
	QMap<QString, QMap<QString, QString>> m_styleColors;
	struct StyleColorRow
	{
		QString key;
		const char* labelKey;
		QLabel* label;
		ColorButton* swatch;
		QLineEdit* hex;
	};
	std::vector<StyleColorRow> m_colorRows;

	QGroupBox*   m_generalGroup      = nullptr;
	QComboBox*   m_languageCombo     = nullptr;
	QComboBox*   m_fpsCombo          = nullptr;
	QComboBox*   m_themeCombo        = nullptr;
	QCheckBox*   m_reducedMotionCheck = nullptr;
	QLabel*      m_themeLabel        = nullptr;
	QLabel*      m_languageLabel     = nullptr;
	QLabel*      m_fpsLabel          = nullptr;
	QLabel*      m_pathLabel         = nullptr;
	QGroupBox*   m_sandboxGroup      = nullptr;
	QLineEdit*   m_readRootsEdit     = nullptr;
	QLineEdit*   m_writeRootsEdit    = nullptr;
	QLineEdit*   m_blockedModulesEdit = nullptr;
	QCheckBox*   m_allowNetworkCheck = nullptr;
	QCheckBox*   m_allowSubprocessCheck = nullptr;
	QCheckBox*   m_allowCtypesCheck  = nullptr;
	QSpinBox*    m_timeLimitSpin     = nullptr;
	QSpinBox*    m_memoryLimitSpin   = nullptr;
	QLabel*      m_readRootsLabel    = nullptr;
	QLabel*      m_writeRootsLabel   = nullptr;
	QLabel*      m_blockedModulesLabel = nullptr;
	QLabel*      m_timeLimitLabel    = nullptr;
	QLabel*      m_memoryLimitLabel  = nullptr;
	QGroupBox*   m_preloadGroup      = nullptr;
	QLineEdit*   m_preloadEdit       = nullptr;
	QLabel*      m_preloadLabel      = nullptr;
	QPushButton* m_resetBtn          = nullptr;
	QPushButton* m_closeBtn          = nullptr;
};

} // namespace neurus
