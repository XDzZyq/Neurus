/**
 * @file test_preferences_dialog.cpp
 * @brief Script Sandbox and Script Preload rows in the Preferences dialog.
 */

#include <gtest/gtest.h>

#include <QtTest/QSignalSpy>
#include <QtTest/QTest>

#include <QCheckBox>
#include <QComboBox>
#include <QLineEdit>
#include <QPushButton>
#include <QSpinBox>
#include <QTabWidget>
#include <QTreeWidget>
#include <QMenu>
#include "ui/UIManager.hpp"
#include "ui/UIContext.hpp"

#include "ui/panels/PreferencesDialog.hpp"
#include "ui/panels/PluginPreferences.hpp"
#include "ui/items/ColorButton.hpp"
#include "ui/utils/Theme.hpp"

using namespace neurus;

TEST(PreferencesDialogTest, SeedsScriptFieldsAndReadsThemBack)
{
	ScriptPreferencesUi script;
	script.readRoots = QStringLiteral("D:/project; D:/shared");
	script.writeRoots = QStringLiteral("D:/project/out");
	script.blockedModules = QStringLiteral("subprocess; ctypes");
	script.preload = QStringLiteral("numpy, json");
	script.allowNetwork = true;
	script.allowSubprocess = true;
	script.allowCtypes = true;
	script.timeLimitSeconds = 12;
	script.memoryLimitMb = 512;

	PreferencesDialog dialog(QStringLiteral("en"), 60, script,
	                         QStringLiteral("preferences.json"));
	const ScriptPreferencesUi shown = dialog.ScriptPreferences();
	EXPECT_EQ(shown.readRoots, script.readRoots);
	EXPECT_EQ(shown.writeRoots, script.writeRoots);
	EXPECT_EQ(shown.blockedModules, script.blockedModules);
	EXPECT_EQ(shown.preload, script.preload);
	EXPECT_TRUE(shown.allowNetwork);
	EXPECT_TRUE(shown.allowSubprocess);
	EXPECT_TRUE(shown.allowCtypes);
	EXPECT_EQ(shown.timeLimitSeconds, 12);
	EXPECT_EQ(shown.memoryLimitMb, 512);
}

TEST(PreferencesDialogTest, EditingAScriptFieldEmitsAChange)
{
	PreferencesDialog dialog(QStringLiteral("en"), 60, ScriptPreferencesUi{},
	                         QStringLiteral("preferences.json"));
	QSignalSpy spy(&dialog, &PreferencesDialog::scriptPreferencesChanged);

	auto* readRoots = dialog.findChild<QLineEdit*>(QStringLiteral("scriptReadRoots"));
	ASSERT_NE(readRoots, nullptr);
	readRoots->setText(QStringLiteral("D:/project"));
	EXPECT_EQ(dialog.ScriptPreferences().readRoots, QStringLiteral("D:/project"));

	auto* network = dialog.findChild<QCheckBox*>(QStringLiteral("scriptAllowNetwork"));
	ASSERT_NE(network, nullptr);
	network->setChecked(true);
	EXPECT_EQ(spy.count(), 1);
	EXPECT_TRUE(dialog.ScriptPreferences().allowNetwork);

	auto* timeLimit = dialog.findChild<QSpinBox*>(QStringLiteral("scriptTimeLimit"));
	ASSERT_NE(timeLimit, nullptr);
	timeLimit->setValue(5);
	EXPECT_EQ(spy.count(), 2);
	EXPECT_EQ(dialog.ScriptPreferences().timeLimitSeconds, 5);
}

TEST(PreferencesDialogTest, AppearanceSyncIsSilentAndEditsEmitValues)
{
	PreferencesDialog dialog(QStringLiteral("en"), 60, ScriptPreferencesUi{},
	                         QStringLiteral("preferences.json"));
	QSignalSpy themeSpy(&dialog, &PreferencesDialog::themeChangeRequested);
	QSignalSpy motionSpy(&dialog, &PreferencesDialog::reducedMotionChangeRequested);
	auto* theme = dialog.findChild<QComboBox*>(QStringLiteral("appearanceTheme"));
	auto* motion = dialog.findChild<QCheckBox*>(QStringLiteral("appearanceReducedMotion"));
	ASSERT_NE(theme, nullptr);
	ASSERT_NE(motion, nullptr);

	dialog.SyncAppearance(QStringLiteral("dark"), true);
	EXPECT_EQ(theme->currentData().toString(), QStringLiteral("dark"));
	EXPECT_TRUE(motion->isChecked());
	EXPECT_EQ(themeSpy.count(), 0);
	EXPECT_EQ(motionSpy.count(), 0);

	theme->setCurrentIndex(theme->findData(QStringLiteral("light")));
	motion->setChecked(false);
	ASSERT_EQ(themeSpy.count(), 1);
	ASSERT_EQ(motionSpy.count(), 1);
	EXPECT_EQ(themeSpy.at(0).at(0).toString(), QStringLiteral("light"));
	EXPECT_FALSE(motionSpy.at(0).at(0).toBool());
}

TEST(PreferencesDialogTest, ResetRestoresAutomaticThemeAndMotion)
{
	PreferencesDialog dialog(QStringLiteral("en"), 60, ScriptPreferencesUi{},
	                         QStringLiteral("preferences.json"));
	dialog.SyncAppearance(QStringLiteral("dark"), true);
	QSignalSpy themeSpy(&dialog, &PreferencesDialog::themeChangeRequested);
	QSignalSpy motionSpy(&dialog, &PreferencesDialog::reducedMotionChangeRequested);
	auto* reset = dialog.findChild<QPushButton*>(QStringLiteral("preferencesResetDefaults"));
	ASSERT_NE(reset, nullptr);
	reset->click();
	ASSERT_EQ(themeSpy.count(), 1);
	ASSERT_EQ(motionSpy.count(), 1);
	EXPECT_EQ(themeSpy.at(0).at(0).toString(), QStringLiteral("auto"));
	EXPECT_FALSE(motionSpy.at(0).at(0).toBool());

	auto* theme = dialog.findChild<QComboBox*>(QStringLiteral("appearanceTheme"));
	auto* motion = dialog.findChild<QCheckBox*>(QStringLiteral("appearanceReducedMotion"));
	ASSERT_NE(theme, nullptr);
	ASSERT_NE(motion, nullptr);
	EXPECT_EQ(theme->currentData().toString(), QStringLiteral("auto"));
	EXPECT_FALSE(motion->isChecked());
}

TEST(PreferencesDialogTest, OrganizesCommonScriptingAndStyleIntoSeparateTabs)
{
	PreferencesDialog dialog(QStringLiteral("en"), 60, ScriptPreferencesUi{},
	                         QStringLiteral("preferences.json"));
	auto* tabs = dialog.findChild<QTabWidget*>(QStringLiteral("preferencesTabs"));
	ASSERT_NE(tabs, nullptr);
	ASSERT_EQ(tabs->count(), 4);
	EXPECT_EQ(tabs->widget(0)->objectName(), QStringLiteral("preferencesCommon"));
	EXPECT_EQ(tabs->widget(1)->objectName(), QStringLiteral("preferencesScripting"));
	EXPECT_EQ(tabs->widget(2)->objectName(), QStringLiteral("preferencesStyle"));
	EXPECT_EQ(tabs->widget(3)->objectName(), QStringLiteral("preferencesPlugins"));
	EXPECT_TRUE(tabs->widget(0)->isAncestorOf(dialog.findChild<QComboBox*>("preferencesLanguage")));
	EXPECT_TRUE(tabs->widget(1)->isAncestorOf(dialog.findChild<QLineEdit*>("scriptReadRoots")));
	EXPECT_TRUE(tabs->widget(2)->isAncestorOf(dialog.findChild<QComboBox*>("appearanceTheme")));
	EXPECT_TRUE(tabs->widget(2)->isAncestorOf(dialog.findChild<QLineEdit*>("styleHex_active")));
	EXPECT_LE(dialog.minimumSizeHint().width(), 680);
}

TEST(PreferencesDialogTest, PluginActionsFollowSelectionAndBusyState)
{
	PluginPreferences page;
	plugin::CatalogSnapshot catalog;
	plugin::PluginDescriptor descriptor;
	descriptor.nameSpace = "studio";
	descriptor.displayName = "Studio";
	descriptor.desiredEnabled = true;
	descriptor.activeEnabled = true;
	catalog.plugins.push_back(descriptor);
	page.Refresh(catalog);
	auto* list = page.findChild<QTreeWidget*>("pluginList");
	auto* disable = page.findChild<QPushButton*>("pluginDisable");
	auto* enable = page.findChild<QPushButton*>("pluginEnable");
	ASSERT_NE(list, nullptr);
	ASSERT_NE(disable, nullptr);
	ASSERT_NE(enable, nullptr);
	QSignalSpy requests(&page, &PluginPreferences::actionRequested);
	list->setCurrentItem(list->topLevelItem(0));
	EXPECT_TRUE(disable->isEnabled());
	EXPECT_FALSE(enable->isEnabled());
	disable->click();
	ASSERT_EQ(requests.count(), 1);
	EXPECT_EQ(requests.at(0).at(0).toString(), "disable");
	EXPECT_EQ(requests.at(0).at(1).toString(), "studio");
	page.SetActivity(true, {});
	EXPECT_FALSE(disable->isEnabled());
	page.SetActivity(false, {});
	page.Refresh({});
	EXPECT_FALSE(disable->isEnabled());
	EXPECT_FALSE(enable->isEnabled());
}

TEST(PreferencesDialogTest, ScriptMenuRefreshesNamespacedContributions)
{
	UIManager window(QStringLiteral("en"), 60, QString());
	plugin::CatalogSnapshot catalog;
	catalog.generation = 1;
	plugin::PluginDescriptor descriptor;
	descriptor.nameSpace = "studio";
	descriptor.activeEnabled = true;
	descriptor.contributions.push_back({plugin::ContributionKind::Script, "prepare", "Prepare", "tools:prepare", {}});
	catalog.plugins.push_back(descriptor);
	UIContext context;
	context.plugins = &catalog;
	window.Refresh(context);
	auto* menu = window.findChild<QMenu*>("pluginScriptsMenu");
	ASSERT_NE(menu, nullptr);
	QMetaObject::invokeMethod(menu, "aboutToShow", Qt::DirectConnection);
	ASSERT_EQ(menu->actions().size(), 1);
	auto* group = menu->actions().front()->menu();
	ASSERT_NE(group, nullptr);
	EXPECT_EQ(group->title(), "studio");
	ASSERT_EQ(group->actions().size(), 1);
	QSignalSpy requests(&window, &UIManager::pluginScriptRequested);
	group->actions().front()->trigger();
	ASSERT_EQ(requests.count(), 1);
	EXPECT_EQ(requests.at(0).at(0).toString(), "studio");
	EXPECT_EQ(requests.at(0).at(1).toString(), "prepare");
	EXPECT_EQ(requests.at(0).at(2).toULongLong(), 1);
	catalog.generation = 2;
	catalog.plugins.front().activeEnabled = false;
	window.Refresh(context);
	QMetaObject::invokeMethod(menu, "aboutToShow", Qt::DirectConnection);
	EXPECT_TRUE(menu->actions().isEmpty());
}

TEST(PreferencesDialogTest, ColorSyncIsSilentAndPaletteEditsRemainIndependent)
{
	PreferencesDialog dialog(QStringLiteral("en"), 60, ScriptPreferencesUi{},
	                         QStringLiteral("preferences.json"));
	std::vector<std::pair<QString, QMap<QString, QString>>> changes;
	QObject::connect(&dialog, &PreferencesDialog::styleColorsChangeRequested,
		[&changes](const QString& scheme, const QMap<QString, QString>& colors) {
			changes.emplace_back(scheme, colors);
		});
	dialog.SyncStyleColors(QStringLiteral("light"), {{QStringLiteral("active"), QStringLiteral("#336699")}});
	dialog.SyncStyleColors(QStringLiteral("dark"), {{QStringLiteral("active"), QStringLiteral("#ffbb55")}});
	EXPECT_TRUE(changes.empty());
	auto* scheme = dialog.findChild<QComboBox*>("stylePaletteScheme");
	auto* hex = dialog.findChild<QLineEdit*>("styleHex_active");
	auto* swatch = dialog.findChild<ColorButton*>("styleColor_active");
	ASSERT_NE(scheme, nullptr);
	ASSERT_NE(hex, nullptr);
	ASSERT_NE(swatch, nullptr);
	EXPECT_EQ(hex->text(), QStringLiteral("#336699"));
	EXPECT_EQ(swatch->color(), QColor(QStringLiteral("#336699")));
	scheme->setCurrentIndex(scheme->findData(QStringLiteral("dark")));
	EXPECT_EQ(hex->text(), QStringLiteral("#FFBB55"));
	hex->setText(QStringLiteral("#123456"));
	QMetaObject::invokeMethod(hex, "editingFinished", Qt::DirectConnection);
	ASSERT_EQ(changes.size(), 1u);
	EXPECT_EQ(changes.back().first, QStringLiteral("dark"));
	EXPECT_EQ(changes.back().second.value(QStringLiteral("active")), QStringLiteral("#123456"));
	dialog.SyncAppearance(QStringLiteral("light"), true);
	dialog.Retranslate();
	EXPECT_EQ(scheme->currentData().toString(), QStringLiteral("dark"));
	EXPECT_EQ(hex->text(), QStringLiteral("#123456"));
	scheme->setCurrentIndex(scheme->findData(QStringLiteral("light")));
	EXPECT_EQ(hex->text(), QStringLiteral("#336699"));
	EXPECT_EQ(changes.size(), 1u);
	hex->setText(QStringLiteral("#xyzxyz"));
	QMetaObject::invokeMethod(hex, "editingFinished", Qt::DirectConnection);
	EXPECT_EQ(changes.size(), 1u);
}

TEST(PreferencesDialogTest, ResetColorsOnlyClearsTheSelectedSchemeAndDefaultsClearBoth)
{
	PreferencesDialog dialog(QStringLiteral("en"), 60, ScriptPreferencesUi{},
	                         QStringLiteral("preferences.json"));
	dialog.SyncStyleColors(QStringLiteral("light"), {{QStringLiteral("active"), QStringLiteral("#336699")}});
	dialog.SyncStyleColors(QStringLiteral("dark"), {{QStringLiteral("active"), QStringLiteral("#ffbb55")}});
	std::vector<std::pair<QString, QMap<QString, QString>>> changes;
	QObject::connect(&dialog, &PreferencesDialog::styleColorsChangeRequested,
		[&changes](const QString& scheme, const QMap<QString, QString>& colors) {
			changes.emplace_back(scheme, colors);
		});
	auto* resetColors = dialog.findChild<QPushButton*>("styleResetColors");
	auto* resetAll = dialog.findChild<QPushButton*>("preferencesResetDefaults");
	auto* scheme = dialog.findChild<QComboBox*>("stylePaletteScheme");
	auto* hex = dialog.findChild<QLineEdit*>("styleHex_active");
	ASSERT_NE(resetColors, nullptr);
	ASSERT_NE(resetAll, nullptr);
	ASSERT_NE(scheme, nullptr);
	ASSERT_NE(hex, nullptr);
	resetColors->click();
	ASSERT_EQ(changes.size(), 1u);
	EXPECT_EQ(changes.front().first, QStringLiteral("light"));
	EXPECT_TRUE(changes.front().second.empty());
	EXPECT_EQ(hex->text(), ColorsFor(ThemePalette(false)).active.name().toUpper());
	scheme->setCurrentIndex(scheme->findData(QStringLiteral("dark")));
	EXPECT_EQ(hex->text(), QStringLiteral("#FFBB55"));
	changes.clear();
	resetAll->click();
	ASSERT_EQ(changes.size(), 2u);
	EXPECT_EQ(changes.at(0).first, QStringLiteral("light"));
	EXPECT_EQ(changes.at(1).first, QStringLiteral("dark"));
	EXPECT_TRUE(changes.at(0).second.empty());
	EXPECT_TRUE(changes.at(1).second.empty());
	EXPECT_EQ(hex->text(), ColorsFor(ThemePalette(true)).active.name().toUpper());
}
