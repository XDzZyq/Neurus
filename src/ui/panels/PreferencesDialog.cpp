#include "panels/PreferencesDialog.hpp"
#include "ui/panels/PluginPreferences.hpp"
#include "ui/UIContext.hpp"

#include "ui/utils/I18n.hpp"
#include "ui/utils/Theme.hpp"
#include "ui/items/ColorButton.hpp"

#include <QCheckBox>
#include <QComboBox>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QRegularExpression>
#include <QRegularExpressionValidator>
#include <QScrollArea>
#include <QTabWidget>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QStandardItemModel>
#include <QVBoxLayout>

#include <utility>

namespace neurus {

namespace {

/// The "follow the system UI language" sentinel, stored verbatim in
/// ~/.neurus/preferences.json and resolved by I18n::setLanguage().
constexpr QLatin1String kAutoLanguage("auto");

/// Row of the language combo that carries kAutoLanguage.
constexpr int kAutoLanguageIndex = 0;

} // namespace

PreferencesDialog::PreferencesDialog(const QString& language, int targetFps,
                                     const ScriptPreferencesUi& script,
                                     const QString& preferencesPath,
                                     QWidget* parent)
	: QDialog(parent)
	, m_language(language)
	, m_targetFps(targetFps)
	, m_preferencesPath(preferencesPath)
{
	setWindowFlag(Qt::WindowContextHelpButtonHint, false);
	resize(680, 620);

	auto* root = new QVBoxLayout(this);
	root->setContentsMargins(12, 12, 12, 12);
	root->setSpacing(UiMetrics::SPACING);
	m_tabs = new QTabWidget(this);
	m_tabs->setObjectName(QStringLiteral("preferencesTabs"));
	m_tabs->addTab(BuildCommonTab(), QString());
	m_tabs->addTab(BuildScriptingTab(), QString());
	m_tabs->addTab(BuildNeuralTab(), QString());
	m_tabs->addTab(BuildStyleTab(), QString());
	m_plugins = new PluginPreferences(this);
	m_tabs->addTab(m_plugins, QString());
	root->addWidget(m_tabs, 1);

	m_applyHint = new QLabel(this);
	m_applyHint->setProperty("themeRole", "muted");
	root->addWidget(m_applyHint);
	m_pathLabel = new QLabel(this);
	m_pathLabel->setObjectName(QStringLiteral("preferencesPath"));
	m_pathLabel->setWordWrap(true);
	m_pathLabel->setTextInteractionFlags(Qt::TextSelectableByMouse);
	m_pathLabel->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
	m_pathLabel->setProperty("themeRole", "muted");
	root->addWidget(m_pathLabel);

	auto* buttonRow = new QHBoxLayout();
	m_resetBtn = new QPushButton(this);
	m_resetBtn->setObjectName(QStringLiteral("preferencesResetDefaults"));
	m_resetBtn->setAutoDefault(false);
	buttonRow->addWidget(m_resetBtn);
	buttonRow->addStretch();
	m_closeBtn = new QPushButton(this);
	m_closeBtn->setObjectName(QStringLiteral("preferencesClose"));
	m_closeBtn->setProperty("primary", true);
	m_closeBtn->setAutoDefault(false);
	buttonRow->addWidget(m_closeBtn);
	root->addLayout(buttonRow);

	connect(m_languageCombo, &QComboBox::currentIndexChanged,
	        this, &PreferencesDialog::OnLanguageChanged);
	connect(m_fpsCombo, &QComboBox::currentIndexChanged,
	        this, &PreferencesDialog::OnTargetFpsChanged);
	connect(m_neuralBackendCombo, &QComboBox::currentIndexChanged, this, [this](int index) {
		if (index >= 0)
		{
			RefreshNeuralStatus();
			emit neuralBackendChangeRequested(m_neuralBackendCombo->itemData(index).toString());
		}
	});
	connect(m_themeCombo, &QComboBox::currentIndexChanged, this, [this](int index) {
		emit themeChangeRequested(m_themeCombo->itemData(index).toString());
	});
	connect(m_reducedMotionCheck, &QCheckBox::toggled,
	        this, &PreferencesDialog::reducedMotionChangeRequested);
	for (auto* edit : {m_readRootsEdit, m_writeRootsEdit, m_blockedModulesEdit, m_preloadEdit})
		connect(edit, &QLineEdit::editingFinished, this, &PreferencesDialog::OnScriptFieldChanged);
	for (auto* check : {m_allowNetworkCheck, m_allowSubprocessCheck, m_allowCtypesCheck})
		connect(check, &QCheckBox::toggled, this, &PreferencesDialog::OnScriptFieldChanged);
	for (auto* spin : {m_timeLimitSpin, m_memoryLimitSpin})
		connect(spin, &QSpinBox::valueChanged, this, &PreferencesDialog::OnScriptFieldChanged);
	connect(m_resetBtn, &QPushButton::clicked, this, &PreferencesDialog::OnResetDefaults);
	connect(m_closeBtn, &QPushButton::clicked, this, &QDialog::accept);
	connect(&I18n::instance(), &I18n::languageChanged, this, &PreferencesDialog::Retranslate);

	SyncFrom(m_language, m_targetFps, script);
	SyncNeuralBackend(QStringLiteral("auto"), false);
	RefreshStyleColors();
	Retranslate();
}

void PreferencesDialog::Refresh(const UIContext& ctx)
{
	m_plugins->Refresh(ctx);
}

QWidget* PreferencesDialog::BuildCommonTab()
{
	auto* page = new QWidget(this);
	page->setObjectName(QStringLiteral("preferencesCommon"));
	auto* layout = new QVBoxLayout(page);
	layout->setContentsMargins(12, 12, 12, 12);
	m_generalGroup = new QGroupBox(page);
	auto* form = new QFormLayout(m_generalGroup);
	form->setContentsMargins(12, 6, 12, 10);
	form->setSpacing(UiMetrics::SPACING);
	form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
	form->setRowWrapPolicy(QFormLayout::WrapLongRows);
	m_languageCombo = new QComboBox(m_generalGroup);
	m_languageCombo->setObjectName(QStringLiteral("preferencesLanguage"));
	m_languageCombo->addItem(QString(), QString(kAutoLanguage));
	for (const auto& lang : I18n::supportedLanguages())
		m_languageCombo->addItem(lang.displayName, lang.code);
	m_languageLabel = new QLabel(m_generalGroup);
	m_languageLabel->setBuddy(m_languageCombo);
	form->addRow(m_languageLabel, m_languageCombo);
	m_fpsCombo = new QComboBox(m_generalGroup);
	m_fpsCombo->setObjectName(QStringLiteral("preferencesTargetFps"));
	for (int fps : {0, 30, 60, 120})
		m_fpsCombo->addItem(QString(), fps);
	m_fpsLabel = new QLabel(m_generalGroup);
	m_fpsLabel->setBuddy(m_fpsCombo);
	form->addRow(m_fpsLabel, m_fpsCombo);
	layout->addWidget(m_generalGroup);
	layout->addStretch();
	return page;
}

QWidget* PreferencesDialog::BuildScriptingTab()
{
	auto* scroll = new QScrollArea(this);
	scroll->setObjectName(QStringLiteral("preferencesScripting"));
	scroll->setWidgetResizable(true);
	scroll->setFrameShape(QFrame::NoFrame);
	scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
	auto* page = new QWidget(scroll);
	auto* layout = new QVBoxLayout(page);
	layout->setContentsMargins(12, 12, 12, 12);
	layout->setSpacing(UiMetrics::SPACING);
	m_sandboxGroup = new QGroupBox(page);
	auto* form = new QFormLayout(m_sandboxGroup);
	form->setContentsMargins(12, 6, 12, 10);
	form->setSpacing(UiMetrics::SPACING);
	form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
	form->setRowWrapPolicy(QFormLayout::WrapLongRows);
	m_readRootsEdit = new QLineEdit(m_sandboxGroup);
	m_writeRootsEdit = new QLineEdit(m_sandboxGroup);
	m_blockedModulesEdit = new QLineEdit(m_sandboxGroup);
	m_readRootsLabel = new QLabel(m_sandboxGroup);
	m_writeRootsLabel = new QLabel(m_sandboxGroup);
	m_blockedModulesLabel = new QLabel(m_sandboxGroup);
	form->addRow(m_readRootsLabel, m_readRootsEdit);
	form->addRow(m_writeRootsLabel, m_writeRootsEdit);
	form->addRow(m_blockedModulesLabel, m_blockedModulesEdit);
	m_allowNetworkCheck = new QCheckBox(m_sandboxGroup);
	m_allowSubprocessCheck = new QCheckBox(m_sandboxGroup);
	m_allowCtypesCheck = new QCheckBox(m_sandboxGroup);
	form->addRow(m_allowNetworkCheck);
	form->addRow(m_allowSubprocessCheck);
	form->addRow(m_allowCtypesCheck);
	m_timeLimitLabel = new QLabel(m_sandboxGroup);
	m_timeLimitSpin = new QSpinBox(m_sandboxGroup);
	m_timeLimitSpin->setRange(0, 3600);
	m_memoryLimitLabel = new QLabel(m_sandboxGroup);
	m_memoryLimitSpin = new QSpinBox(m_sandboxGroup);
	m_memoryLimitSpin->setRange(0, 65536);
	form->addRow(m_timeLimitLabel, m_timeLimitSpin);
	form->addRow(m_memoryLimitLabel, m_memoryLimitSpin);
	m_readRootsEdit->setObjectName(QStringLiteral("scriptReadRoots"));
	m_writeRootsEdit->setObjectName(QStringLiteral("scriptWriteRoots"));
	m_blockedModulesEdit->setObjectName(QStringLiteral("scriptBlockedModules"));
	m_allowNetworkCheck->setObjectName(QStringLiteral("scriptAllowNetwork"));
	m_allowSubprocessCheck->setObjectName(QStringLiteral("scriptAllowSubprocess"));
	m_allowCtypesCheck->setObjectName(QStringLiteral("scriptAllowCtypes"));
	m_timeLimitSpin->setObjectName(QStringLiteral("scriptTimeLimit"));
	m_memoryLimitSpin->setObjectName(QStringLiteral("scriptMemoryLimit"));
	layout->addWidget(m_sandboxGroup);
	m_preloadGroup = new QGroupBox(page);
	auto* preloadForm = new QFormLayout(m_preloadGroup);
	preloadForm->setContentsMargins(12, 6, 12, 10);
	preloadForm->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
	preloadForm->setRowWrapPolicy(QFormLayout::WrapLongRows);
	m_preloadEdit = new QLineEdit(m_preloadGroup);
	m_preloadEdit->setObjectName(QStringLiteral("scriptPreload"));
	m_preloadLabel = new QLabel(m_preloadGroup);
	preloadForm->addRow(m_preloadLabel, m_preloadEdit);
	layout->addWidget(m_preloadGroup);
	layout->addStretch();
	scroll->setWidget(page);
	return scroll;
}

QWidget* PreferencesDialog::BuildNeuralTab()
{
	auto* page = new QWidget(this);
	page->setObjectName(QStringLiteral("preferencesNeural"));
	auto* layout = new QVBoxLayout(page);
	layout->setContentsMargins(12, 12, 12, 12);
	layout->setSpacing(UiMetrics::SPACING);
	m_neuralGroup = new QGroupBox(page);
	auto* form = new QFormLayout(m_neuralGroup);
	form->setContentsMargins(12, 6, 12, 10);
	form->setSpacing(UiMetrics::SPACING);
	form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
	m_neuralBackendCombo = new QComboBox(m_neuralGroup);
	m_neuralBackendCombo->setObjectName(QStringLiteral("neuralBackend"));
	for (const auto& backend : {QStringLiteral("auto"), QStringLiteral("cpu"), QStringLiteral("cuda")})
		m_neuralBackendCombo->addItem(QString(), backend);
	m_neuralBackendLabel = new QLabel(m_neuralGroup);
	m_neuralBackendLabel->setBuddy(m_neuralBackendCombo);
	form->addRow(m_neuralBackendLabel, m_neuralBackendCombo);
	layout->addWidget(m_neuralGroup);
	m_neuralHint = new QLabel(page);
	m_neuralHint->setWordWrap(true);
	m_neuralHint->setProperty("themeRole", "muted");
	layout->addWidget(m_neuralHint);
	m_neuralStatus = new QLabel(page);
	m_neuralStatus->setWordWrap(true);
	layout->addWidget(m_neuralStatus);
	layout->addStretch();
	return page;
}

QWidget* PreferencesDialog::BuildStyleTab()
{
	auto* scroll = new QScrollArea(this);
	scroll->setObjectName(QStringLiteral("preferencesStyle"));
	scroll->setWidgetResizable(true);
	scroll->setFrameShape(QFrame::NoFrame);
	scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
	auto* page = new QWidget(scroll);
	auto* layout = new QVBoxLayout(page);
	layout->setContentsMargins(12, 12, 12, 12);
	layout->setSpacing(UiMetrics::SPACING);
	m_appearanceGroup = new QGroupBox(page);
	auto* appearance = new QFormLayout(m_appearanceGroup);
	appearance->setContentsMargins(12, 6, 12, 10);
	appearance->setSpacing(UiMetrics::SPACING);
	appearance->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
	m_themeCombo = new QComboBox(m_appearanceGroup);
	m_themeCombo->setObjectName(QStringLiteral("appearanceTheme"));
	for (const auto& mode : {QStringLiteral("auto"), QStringLiteral("light"), QStringLiteral("dark")})
		m_themeCombo->addItem(QString(), mode);
	m_themeLabel = new QLabel(m_appearanceGroup);
	m_themeLabel->setBuddy(m_themeCombo);
	appearance->addRow(m_themeLabel, m_themeCombo);
	m_reducedMotionCheck = new QCheckBox(m_appearanceGroup);
	m_reducedMotionCheck->setObjectName(QStringLiteral("appearanceReducedMotion"));
	appearance->addRow(m_reducedMotionCheck);
	layout->addWidget(m_appearanceGroup);

	m_colorsGroup = new QGroupBox(page);
	auto* colors = new QFormLayout(m_colorsGroup);
	colors->setContentsMargins(12, 6, 12, 10);
	colors->setSpacing(UiMetrics::SPACING);
	colors->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
	m_paletteCombo = new QComboBox(m_colorsGroup);
	m_paletteCombo->setObjectName(QStringLiteral("stylePaletteScheme"));
	m_paletteCombo->addItem(QString(), QStringLiteral("light"));
	m_paletteCombo->addItem(QString(), QStringLiteral("dark"));
	m_paletteLabel = new QLabel(m_colorsGroup);
	m_paletteLabel->setBuddy(m_paletteCombo);
	colors->addRow(m_paletteLabel, m_paletteCombo);

	const std::pair<const char*, const char*> definitions[] = {
		{"window", N_("Window")},
		{"base", N_("Input background")},
		{"alternateBase", N_("Raised surface")},
		{"text", N_("Text")},
		{"mutedText", N_("Secondary text")},
		{"border", N_("Control border")},
		{"active", N_("Accent")},
		{"selected", N_("Selection")}
	};
	for (const auto& [key, labelKey] : definitions)
	{
		auto* label = new QLabel(m_colorsGroup);
		auto* row = new QWidget(m_colorsGroup);
		auto* rowLayout = new QHBoxLayout(row);
		rowLayout->setContentsMargins(0, 0, 0, 0);
		rowLayout->setSpacing(UiMetrics::SPACING);
		auto* swatch = new ColorButton(false, row);
		swatch->setObjectName(QStringLiteral("styleColor_%1").arg(QString::fromLatin1(key)));
		swatch->setFixedSize(48, 26);
		swatch->setAutoDefault(false);
		auto* hex = new QLineEdit(row);
		hex->setObjectName(QStringLiteral("styleHex_%1").arg(QString::fromLatin1(key)));
		hex->setMaxLength(7);
		hex->setPlaceholderText(QStringLiteral("#RRGGBB"));
		hex->setValidator(new QRegularExpressionValidator(
			QRegularExpression(QStringLiteral("#[0-9A-Fa-f]{6}")), hex));
		label->setBuddy(hex);
		rowLayout->addWidget(swatch);
		rowLayout->addWidget(hex, 1);
		colors->addRow(label, row);
		const QString colorKey = QString::fromLatin1(key);
		m_colorRows.push_back({colorKey, labelKey, label, swatch, hex});
		connect(swatch, &ColorButton::colorChanged, this, [this, colorKey](const QColor& color) {
			ApplyStyleColor(colorKey, color);
		});
		connect(hex, &QLineEdit::editingFinished, this, [this, colorKey, hex] {
			if (hex->hasAcceptableInput())
				ApplyStyleColor(colorKey, QColor(hex->text()));
		});
	}
	auto* paletteFooter = new QHBoxLayout();
	m_colorHint = new QLabel(m_colorsGroup);
	m_colorHint->setWordWrap(true);
	m_colorHint->setProperty("themeRole", "muted");
	paletteFooter->addWidget(m_colorHint, 1);
	m_resetColorsBtn = new QPushButton(m_colorsGroup);
	m_resetColorsBtn->setObjectName(QStringLiteral("styleResetColors"));
	m_resetColorsBtn->setAutoDefault(false);
	paletteFooter->addWidget(m_resetColorsBtn);
	colors->addRow(paletteFooter);
	layout->addWidget(m_colorsGroup);
	layout->addStretch();
	connect(m_paletteCombo, &QComboBox::currentIndexChanged,
	        this, &PreferencesDialog::RefreshStyleColors);
	connect(m_resetColorsBtn, &QPushButton::clicked, this, [this] {
		const QString scheme = m_paletteCombo->currentData().toString();
		m_styleColors[scheme].clear();
		RefreshStyleColors();
		emit styleColorsChangeRequested(scheme, {});
	});
	scroll->setWidget(page);
	return scroll;
}

void PreferencesDialog::RefreshStyleColors()
{
	const QString scheme = m_paletteCombo->currentData().toString();
	const auto colors = ColorsFor(ThemePalette(scheme == QStringLiteral("dark"), m_styleColors.value(scheme)));
	const QMap<QString, QColor> resolved{
		{QStringLiteral("window"), colors.window}, {QStringLiteral("base"), colors.base},
		{QStringLiteral("alternateBase"), colors.alternateBase}, {QStringLiteral("text"), colors.text},
		{QStringLiteral("mutedText"), colors.mutedText}, {QStringLiteral("border"), colors.border},
		{QStringLiteral("active"), colors.active}, {QStringLiteral("selected"), colors.selected}
	};
	for (const auto& row : m_colorRows)
	{
		const auto color = resolved.value(row.key);
		row.swatch->setColor(color);
		const QSignalBlocker blocker(row.hex);
		row.hex->setText(color.name(QColor::HexRgb).toUpper());
	}
}

void PreferencesDialog::ApplyStyleColor(const QString& key, const QColor& color)
{
	if (!color.isValid())
		return;
	const QString scheme = m_paletteCombo->currentData().toString();
	const QString value = color.name(QColor::HexRgb);
	if (m_styleColors.value(scheme).value(key) == value)
		return;
	m_styleColors[scheme][key] = value;
	RefreshStyleColors();
	emit styleColorsChangeRequested(scheme, m_styleColors.value(scheme));
}

void PreferencesDialog::SyncStyleColors(const QString& scheme, const QMap<QString, QString>& colors)
{
	if (scheme != QStringLiteral("light") && scheme != QStringLiteral("dark"))
		return;
	m_styleColors[scheme] = colors;
	if (m_paletteCombo->currentData().toString() == scheme)
		RefreshStyleColors();
}

void PreferencesDialog::Retranslate()
{
	auto& i18n = I18n::instance();

	setWindowTitle(i18n.translateCtx("Preferences", "Dialog"));
	m_tabs->setTabText(0, i18n.translate("Common"));
	m_tabs->setTabText(1, i18n.translate("Scripting"));
	m_tabs->setTabText(2, i18n.translate("Neural"));
	m_tabs->setTabText(3, i18n.translate("Style"));
	m_tabs->setTabText(4, i18n.translate("Plugins"));
	m_neuralGroup->setTitle(i18n.translate("Neural execution"));
	m_neuralBackendLabel->setText(i18n.translate("Backend"));
	m_neuralBackendCombo->setItemText(0, i18n.translate("Automatic"));
	m_neuralBackendCombo->setItemText(1, QStringLiteral("CPU"));
	m_neuralBackendCombo->setItemText(2, QStringLiteral("CUDA"));
	m_neuralHint->setText(i18n.translate("Automatic uses CUDA when available, otherwise CPU."));
	RefreshNeuralStatus();
	m_plugins->Retranslate();
	m_generalGroup->setTitle(i18n.translate("General"));
	m_appearanceGroup->setTitle(i18n.translate("Appearance"));
	m_colorsGroup->setTitle(i18n.translate("Palette colors"));
	m_paletteLabel->setText(i18n.translate("Edit palette"));
	m_paletteCombo->setItemText(0, i18n.translateCtx("Light", "Theme"));
	m_paletteCombo->setItemText(1, i18n.translateCtx("Dark", "Theme"));
	m_colorHint->setText(i18n.translate("Colors apply when this palette is active."));
	m_resetColorsBtn->setText(i18n.translate("Reset colors"));
	m_applyHint->setText(i18n.translate("Plugin dependency changes may require a restart."));
	for (const auto& row : m_colorRows)
	{
		const QString label = i18n.translate(row.labelKey);
		row.label->setText(label);
		row.swatch->setAccessibleName(label);
		row.hex->setAccessibleName(label);
		row.hex->setToolTip(i18n.translate("Use a six-digit hex color: #RRGGBB."));
	}
	m_languageLabel->setText(i18n.translate("Language"));
	m_fpsLabel->setText(i18n.translate("Target FPS"));
	m_themeLabel->setText(i18n.translate("Theme"));
	m_themeCombo->setItemText(0, i18n.translate("Automatic"));
	m_themeCombo->setItemText(1, i18n.translateCtx("Light", "Theme"));
	m_themeCombo->setItemText(2, i18n.translateCtx("Dark", "Theme"));
	m_reducedMotionCheck->setText(i18n.translate("Reduce motion"));

	// Language combo: only the "auto" row is translated; the rest name their
	// own language and read the same whatever the active one is.
	m_languageCombo->setItemText(kAutoLanguageIndex,
	                             i18n.translate("System default"));

	// FPS combo: item 0 is "Unlimited"; numeric items keep their numbers.
	m_fpsCombo->setItemText(0, i18n.translate("Unlimited"));
	m_fpsCombo->setItemText(1, QStringLiteral("30"));
	m_fpsCombo->setItemText(2, QStringLiteral("60"));
	m_fpsCombo->setItemText(3, QStringLiteral("120"));

	m_sandboxGroup->setTitle(i18n.translate("Script Sandbox"));
	m_readRootsLabel->setText(i18n.translate("Read roots"));
	m_writeRootsLabel->setText(i18n.translate("Write roots"));
	m_blockedModulesLabel->setText(i18n.translate("Blocked modules"));
	m_allowNetworkCheck->setText(i18n.translate("Allow network"));
	m_allowSubprocessCheck->setText(i18n.translate("Allow subprocess"));
	m_allowCtypesCheck->setText(i18n.translate("Allow ctypes"));
	m_timeLimitLabel->setText(i18n.translate("Time limit (s)"));
	m_memoryLimitLabel->setText(i18n.translate("Memory limit (MB)"));
	m_readRootsEdit->setPlaceholderText(
		i18n.translateCtx("Semicolon-separated; empty uses the project directory", "Placeholder"));
	m_writeRootsEdit->setPlaceholderText(
		i18n.translateCtx("Semicolon-separated; empty uses the project directory", "Placeholder"));
	m_blockedModulesEdit->setPlaceholderText(
		i18n.translateCtx("Semicolon-separated module names", "Placeholder"));
	m_preloadGroup->setTitle(i18n.translate("Script Preload"));
	m_preloadLabel->setText(i18n.translate("Preload packages"));
	m_preloadEdit->setPlaceholderText(
		i18n.translateCtx("Comma- or semicolon-separated package names", "Placeholder"));

	m_pathLabel->setText(i18n.translate("Preferences file") + QStringLiteral(": ")
	                     + m_preferencesPath);
	m_resetBtn->setText(i18n.translate("Reset to Defaults"));
	m_closeBtn->setText(i18n.translate("Close"));
}

void PreferencesDialog::SyncFrom(const QString& language, int targetFps,
                                 const ScriptPreferencesUi& script)
{
	m_language = language;
	m_targetFps = targetFps;

	// "auto" is a real row, so findData() resolves it like any other code; an
	// unrecognised code falls back to the system-default row rather than to a
	// specific language.
	const int langIndex = m_languageCombo->findData(language);
	{
		QSignalBlocker block(m_languageCombo);
		m_languageCombo->setCurrentIndex(langIndex >= 0 ? langIndex
		                                                : kAutoLanguageIndex);
	}

	const int fpsIndex = m_fpsCombo->findData(targetFps);
	{
		QSignalBlocker block(m_fpsCombo);
		m_fpsCombo->setCurrentIndex(fpsIndex >= 0 ? fpsIndex : 2);  // default 60
	}

	m_syncing = true;
	m_readRootsEdit->setText(script.readRoots);
	m_writeRootsEdit->setText(script.writeRoots);
	m_blockedModulesEdit->setText(script.blockedModules);
	m_preloadEdit->setText(script.preload);
	m_allowNetworkCheck->setChecked(script.allowNetwork);
	m_allowSubprocessCheck->setChecked(script.allowSubprocess);
	m_allowCtypesCheck->setChecked(script.allowCtypes);
	m_timeLimitSpin->setValue(script.timeLimitSeconds);
	m_memoryLimitSpin->setValue(script.memoryLimitMb);
	m_syncing = false;
}

void PreferencesDialog::SyncAppearance(const QString& theme, bool reducedMotion)
{
	const QSignalBlocker themeBlock(m_themeCombo);
	const QSignalBlocker motionBlock(m_reducedMotionCheck);
	const int index = m_themeCombo->findData(theme);
	m_themeCombo->setCurrentIndex(index >= 0 ? index : 0);
	m_reducedMotionCheck->setChecked(reducedMotion);
}

void PreferencesDialog::SyncNeuralBackend(const QString& backend, bool cudaAvailable)
{
	const QSignalBlocker block(m_neuralBackendCombo);
	m_cudaAvailable = cudaAvailable;
	auto* model = qobject_cast<QStandardItemModel*>(m_neuralBackendCombo->model());
	model->item(2)->setEnabled(cudaAvailable);
	const int index = m_neuralBackendCombo->findData(backend);
	m_neuralBackendCombo->setCurrentIndex(index >= 0 ? index : 0);
	RefreshNeuralStatus();
}

void PreferencesDialog::RefreshNeuralStatus()
{
	auto& i18n = I18n::instance();
	m_neuralStatus->setText(m_cudaAvailable
		? i18n.translate("CUDA is available on the selected Vulkan device.")
		: i18n.translate("CUDA is unavailable; neural passes use CPU."));
}

ScriptPreferencesUi PreferencesDialog::ScriptPreferences() const
{
	ScriptPreferencesUi script;
	script.readRoots = m_readRootsEdit->text();
	script.writeRoots = m_writeRootsEdit->text();
	script.blockedModules = m_blockedModulesEdit->text();
	script.preload = m_preloadEdit->text();
	script.allowNetwork = m_allowNetworkCheck->isChecked();
	script.allowSubprocess = m_allowSubprocessCheck->isChecked();
	script.allowCtypes = m_allowCtypesCheck->isChecked();
	script.timeLimitSeconds = m_timeLimitSpin->value();
	script.memoryLimitMb = m_memoryLimitSpin->value();
	return script;
}

void PreferencesDialog::OnScriptFieldChanged()
{
	if (!m_syncing)
	{
		emit scriptPreferencesChanged();
	}
}

void PreferencesDialog::OnLanguageChanged(int index)
{
	emit languageChangeRequested(m_languageCombo->itemData(index).toString());
}

void PreferencesDialog::OnTargetFpsChanged(int index)
{
	emit targetFpsChangeRequested(m_fpsCombo->itemData(index).toInt());
}

void PreferencesDialog::OnResetDefaults()
{
	// Reset to the shipped defaults - "auto" and 60 FPS - applying and
	// persisting through the same signals as manual edits. Resetting to the
	// resolved system code would silently pin today's system language.
	if (m_languageCombo->currentIndex() != kAutoLanguageIndex)
		m_languageCombo->setCurrentIndex(kAutoLanguageIndex);  // → OnLanguageChanged
	else
		emit languageChangeRequested(QString(kAutoLanguage));

	if (m_fpsCombo->currentIndex() != 2)
		m_fpsCombo->setCurrentIndex(2);  // triggers OnTargetFpsChanged
	else
		emit targetFpsChangeRequested(60);
	if (m_neuralBackendCombo->currentIndex() != 0)
		m_neuralBackendCombo->setCurrentIndex(0);
	else
		emit neuralBackendChangeRequested(QStringLiteral("auto"));

	SyncAppearance(QStringLiteral("auto"), false);
	emit themeChangeRequested(QStringLiteral("auto"));
	emit reducedMotionChangeRequested(false);
	m_styleColors.clear();
	RefreshStyleColors();
	emit styleColorsChangeRequested(QStringLiteral("light"), {});
	emit styleColorsChangeRequested(QStringLiteral("dark"), {});

	m_syncing = true;
	m_readRootsEdit->clear();
	m_writeRootsEdit->clear();
	m_blockedModulesEdit->clear();
	m_preloadEdit->clear();
	m_allowNetworkCheck->setChecked(false);
	m_allowSubprocessCheck->setChecked(false);
	m_allowCtypesCheck->setChecked(false);
	m_timeLimitSpin->setValue(30);
	m_memoryLimitSpin->setValue(0);
	m_syncing = false;
	emit scriptPreferencesChanged();
}

} // namespace neurus
