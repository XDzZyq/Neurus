/**
 * @file test_preferences_dialog.cpp
 * @brief Script Sandbox and Script Preload rows in the Preferences dialog.
 */

#include <gtest/gtest.h>

#include <QtTest/QSignalSpy>
#include <QtTest/QTest>

#include <QCheckBox>
#include <QAbstractButton>
#include <QAbstractItemModel>
#include <QApplication>
#include <QComboBox>
#include <QLineEdit>
#include <QPushButton>
#include <QScrollArea>
#include <QScrollBar>
#include <QSpinBox>
#include <QTabWidget>
#include <QMenu>
#include "ui/UIManager.hpp"
#include "ui/UIContext.hpp"
#include "ui/events/UIEvents.hpp"

#include "ui/panels/PreferencesDialog.hpp"
#include "ui/panels/PluginPreferences.hpp"
#include "ui/items/PluginRow.hpp"
#include "ui/items/ColorButton.hpp"
#include "ui/utils/Theme.hpp"

#include <cstdint>
#include <string>
#include <tuple>
#include <vector>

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

TEST(PreferencesDialogTest, NeuralBackendShowsAvailabilityAndEmitsSelection)
{
	PreferencesDialog dialog(QStringLiteral("en"), 60, ScriptPreferencesUi{},
	                         QStringLiteral("preferences.json"));
	auto* backend = dialog.findChild<QComboBox*>(QStringLiteral("neuralBackend"));
	ASSERT_NE(backend, nullptr);
	QSignalSpy spy(&dialog, &PreferencesDialog::neuralBackendChangeRequested);
	dialog.SyncNeuralBackend(QStringLiteral("cpu"), false);
	EXPECT_EQ(spy.count(), 0);
	EXPECT_EQ(backend->currentData().toString(), QStringLiteral("cpu"));
	EXPECT_FALSE(backend->model()->flags(backend->model()->index(2, 0)) & Qt::ItemIsEnabled);
	dialog.SyncNeuralBackend(QStringLiteral("cpu"), true);
	EXPECT_TRUE(backend->model()->flags(backend->model()->index(2, 0)) & Qt::ItemIsEnabled);
	backend->setCurrentIndex(2);
	ASSERT_EQ(spy.count(), 1);
	EXPECT_EQ(spy.at(0).at(0).toString(), QStringLiteral("cuda"));
}

TEST(PreferencesDialogTest, OrganizesCommonScriptingNeuralAndStyleIntoSeparateTabs)
{
	PreferencesDialog dialog(QStringLiteral("en"), 60, ScriptPreferencesUi{},
	                         QStringLiteral("preferences.json"));
	auto* tabs = dialog.findChild<QTabWidget*>(QStringLiteral("preferencesTabs"));
	ASSERT_NE(tabs, nullptr);
	ASSERT_EQ(tabs->count(), 5);
	EXPECT_EQ(tabs->widget(0)->objectName(), QStringLiteral("preferencesCommon"));
	EXPECT_EQ(tabs->widget(1)->objectName(), QStringLiteral("preferencesScripting"));
	EXPECT_EQ(tabs->widget(2)->objectName(), QStringLiteral("preferencesNeural"));
	EXPECT_EQ(tabs->widget(3)->objectName(), QStringLiteral("preferencesStyle"));
	EXPECT_EQ(tabs->widget(4)->objectName(), QStringLiteral("preferencesPlugins"));
	EXPECT_TRUE(tabs->widget(0)->isAncestorOf(dialog.findChild<QComboBox*>("preferencesLanguage")));
	EXPECT_TRUE(tabs->widget(1)->isAncestorOf(dialog.findChild<QLineEdit*>("scriptReadRoots")));
	EXPECT_TRUE(tabs->widget(2)->isAncestorOf(dialog.findChild<QComboBox*>("neuralBackend")));
	EXPECT_TRUE(tabs->widget(3)->isAncestorOf(dialog.findChild<QComboBox*>("appearanceTheme")));
	EXPECT_TRUE(tabs->widget(3)->isAncestorOf(dialog.findChild<QLineEdit*>("styleHex_active")));
	EXPECT_LE(dialog.minimumSizeHint().width(), 680);
}

TEST(PreferencesDialogTest, PluginActionsFollowSelectionAndBusyState)
{
	PluginPreferences page;
	plugin::CatalogSnapshot catalog;
	catalog.generation = 1;
	plugin::PluginDescriptor descriptor;
	descriptor.nameSpace = "studio";
	descriptor.displayName = "Studio";
	descriptor.desiredEnabled = true;
	descriptor.activeEnabled = true;
	catalog.plugins.push_back(descriptor);
	UIContext context;
	context.plugins = &catalog;
	page.Refresh(context);
	auto* row = page.findChild<PluginRow*>("pluginRow");
	ASSERT_NE(row, nullptr);
	EXPECT_EQ(row->NameSpace(), "studio");
	auto* toggle = row->findChild<QAbstractButton*>("pluginEnable");
	auto* validate = page.findChild<QPushButton*>("pluginValidateAll");
	ASSERT_NE(toggle, nullptr);
	ASSERT_NE(validate, nullptr);
	std::vector<std::tuple<std::string, std::string, std::string, std::uint64_t>> requests;
	QObject::connect(&page, &PluginPreferences::actionRequested, &page,
		[&requests](const std::string& action, const std::string& nameSpace,
		            const std::string& value, std::uint64_t generation) {
			requests.emplace_back(action, nameSpace, value, generation);
		});
	EXPECT_TRUE(toggle->isChecked());
	toggle->click();
	ASSERT_EQ(requests.size(), 1u);
	EXPECT_EQ(std::get<0>(requests.back()), "disable");
	EXPECT_EQ(std::get<1>(requests.back()), "studio");
	EXPECT_EQ(std::get<2>(requests.back()), "");
	EXPECT_EQ(std::get<3>(requests.back()), 0u);
	context.pluginBusy = true;
	page.Refresh(context);
	EXPECT_FALSE(toggle->isEnabled());
	EXPECT_FALSE(validate->isEnabled());
	context.pluginBusy = false;
	page.Refresh(context);
	EXPECT_TRUE(toggle->isChecked());
	EXPECT_EQ(requests.size(), 1u);
	EXPECT_TRUE(validate->isEnabled());
	validate->click();
	ASSERT_EQ(requests.size(), 2u);
	EXPECT_EQ(std::get<0>(requests.back()), "validate_all");
	EXPECT_TRUE(std::get<1>(requests.back()).empty());
}

TEST(PreferencesDialogTest, PluginRowsAreReusedWhenCatalogChanges)
{
	PluginPreferences page;
	plugin::CatalogSnapshot catalog;
	catalog.generation = 1;
	plugin::PluginDescriptor first;
	first.nameSpace = "first";
	first.displayName = "First";
	catalog.plugins.push_back(first);
	UIContext context;
	context.plugins = &catalog;
	page.Refresh(context);
	auto* firstRow = page.findChild<PluginRow*>("pluginRow");
	ASSERT_NE(firstRow, nullptr);
	catalog.generation = 2;
	catalog.plugins[0].nameSpace = "second";
	catalog.plugins[0].displayName = "Second";
	page.Refresh(context);
	EXPECT_EQ(page.findChildren<PluginRow*>().size(), 1);
	EXPECT_EQ(firstRow->NameSpace(), "second");
	catalog.generation = 3;
	catalog.plugins.clear();
	page.Refresh(context);
	EXPECT_TRUE(firstRow->isHidden());
	catalog.generation = 4;
	catalog.plugins.push_back(first);
	page.Refresh(context);
	EXPECT_EQ(page.findChildren<PluginRow*>().size(), 1);
	EXPECT_EQ(firstRow->NameSpace(), "first");
	EXPECT_FALSE(firstRow->isHidden());
}

TEST(PreferencesDialogTest, PluginListScrollsWithoutMovingFooter)
{
	PluginPreferences page;
	page.resize(640, 260);
	plugin::CatalogSnapshot catalog;
	catalog.generation = 1;
	for (int i = 0; i < 20; ++i)
	{
		plugin::PluginDescriptor plugin;
		plugin.nameSpace = "provider" + std::to_string(i);
		plugin.displayName = "Plugin " + std::to_string(i);
		catalog.plugins.push_back(plugin);
	}
	UIContext context;
	context.plugins = &catalog;
	page.Refresh(context);
	page.show();
	QApplication::processEvents();
	auto* list = page.findChild<QScrollArea*>("pluginList");
	auto* footer = page.findChild<QPushButton*>("pluginSyncAll");
	ASSERT_NE(list, nullptr);
	ASSERT_NE(footer, nullptr);
	ASSERT_GT(list->verticalScrollBar()->maximum(), 0);
	const QRect footerBefore = footer->geometry();
	list->verticalScrollBar()->setValue(list->verticalScrollBar()->maximum());
	QApplication::processEvents();
	EXPECT_EQ(footer->geometry(), footerBefore);
	EXPECT_GT(footer->mapTo(&page, QPoint(0, 0)).y(), list->mapTo(&page, QPoint(0, 0)).y());
	for (auto* row : page.findChildren<PluginRow*>())
		EXPECT_EQ(row->height(), 46);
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
	std::vector<std::tuple<std::string, std::string, std::string, std::uint64_t>> requests;
	QObject::connect(&UIEvents::instance(), &UIEvents::pluginActionRequested, &window,
		[&requests](const std::string& action, const std::string& nameSpace,
		            const std::string& value, std::uint64_t generation) {
			requests.emplace_back(action, nameSpace, value, generation);
		});
	group->actions().front()->trigger();
	ASSERT_EQ(requests.size(), 1u);
	EXPECT_EQ(std::get<0>(requests.back()), "invoke_script");
	EXPECT_EQ(std::get<1>(requests.back()), "studio");
	EXPECT_EQ(std::get<2>(requests.back()), "prepare");
	EXPECT_EQ(std::get<3>(requests.back()), 1u);
	catalog.generation = 2;
	catalog.plugins.front().activeEnabled = false;
	window.Refresh(context);
	// An entry in an already-open menu retains the generation it was displayed with.
	group->actions().front()->trigger();
	ASSERT_EQ(requests.size(), 2u);
	EXPECT_EQ(std::get<3>(requests.back()), 1u);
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
