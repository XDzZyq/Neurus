/**
 * @file test_run_script_menu.cpp
 * @brief The Tools menu exposes a "Run Script" action.
 *
 * Its trigger is exercised manually (it opens a file dialog and requests a run
 * over UIEvents); this pins that the action exists and is translated.
 */

#include <gtest/gtest.h>

#include <memory>

#include <QAction>
#include <QKeySequence>
#include <QString>

#include "ui/UIManager.hpp"
#include "ui/events/UIEvents.hpp"
#include "ui/menu/HistoryMenu.hpp"
#include "ui/menu/PluginScriptsMenu.hpp"
#include "ui/utils/I18n.hpp"
#include "editor/operations/HistoryView.hpp"

using namespace neurus;

TEST(RunScriptMenu, ToolsMenuHasRunScriptAction)
{
	auto win = std::make_unique<UIManager>(QStringLiteral("en"), 60, QString());

	auto* action = win->findChild<QAction*>(QStringLiteral("runScriptAction"));
	ASSERT_NE(action, nullptr);
	EXPECT_FALSE(action->text().isEmpty());
}

TEST(RunScriptMenu, RegisteredHistoryMenusRefreshOrderingAndEmptyState)
{
	UIManager window(QStringLiteral("en"), 60, QString());
	const auto menus = window.findChildren<HistoryMenu*>();
	ASSERT_EQ(menus.size(), 2);
	int undoRequests = 0;
	int redoRequests = 0;
	QObject::connect(&UIEvents::instance(), &UIEvents::undoRequested, &window,
		[&](const auto&) { ++undoRequests; });
	QObject::connect(&UIEvents::instance(), &UIEvents::redoRequested, &window,
		[&](const auto&) { ++redoRequests; });
	for (auto* action : window.actions())
	{
		if (action->shortcuts().contains(QKeySequence::Undo)) action->trigger();
		if (action->shortcuts().contains(QKeySequence::Redo))
		{
			EXPECT_TRUE(action->shortcuts().contains(QKeySequence("Ctrl+Shift+Z")));
			action->trigger();
		}
	}
	EXPECT_EQ(undoRequests, 1);
	EXPECT_EQ(redoRequests, 1);
	HistoryView history;
	history.undo = {"First edit", "Second edit"};
	history.redo = {"Next redo", "Later redo"};
	UIContext context;
	context.history = &history;
	window.Refresh(context);
	for (auto* menu : menus)
	{
		EXPECT_TRUE(menu->menuAction()->isEnabled());
		ASSERT_TRUE(QMetaObject::invokeMethod(menu, "aboutToShow", Qt::DirectConnection));
		ASSERT_EQ(menu->actions().size(), 2);
		const bool undo = menu->title() == QStringLiteral("&Undo");
		EXPECT_EQ(menu->actions()[0]->text(), undo ? "Second edit" : "Next redo");
		EXPECT_EQ(menu->actions()[1]->text(), undo ? "First edit" : "Later redo");
		for (auto* action : menu->actions()) EXPECT_FALSE(action->isEnabled());
	}
	history.undo.clear();
	history.redo.clear();
	window.Refresh(context);
	for (auto* menu : menus)
	{
		EXPECT_FALSE(menu->menuAction()->isEnabled());
		ASSERT_TRUE(QMetaObject::invokeMethod(menu, "aboutToShow", Qt::DirectConnection));
		EXPECT_TRUE(menu->actions().isEmpty());
	}
}

TEST(RunScriptMenu, RegisteredMenusRetranslateTitlesAndStaticActions)
{
	UIManager window(QStringLiteral("en"), 60, QString());
	auto* scripts = window.findChild<PluginScriptsMenu*>();
	auto* run = window.findChild<QAction*>(QStringLiteral("runScriptAction"));
	ASSERT_NE(scripts, nullptr);
	ASSERT_NE(run, nullptr);
	const QString englishAction = run->text();
	I18n::instance().setLanguage("zh_CN");
	EXPECT_EQ(scripts->title(), I18n::instance().translate("Scripts"));
	EXPECT_NE(scripts->title(), QStringLiteral("Scripts"));
	EXPECT_NE(run->text(), englishAction);
	I18n::instance().setLanguage("en");
	EXPECT_EQ(scripts->title(), QStringLiteral("Scripts"));
	EXPECT_EQ(run->text(), englishAction);
}
