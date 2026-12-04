/**
 * @file test_script_console_panel.cpp
 * @brief Smoke tests for the Script Console dock panel.
 *
 * The panel is driven by `UIContext::scriptConsole` and emits run requests;
 * these tests cover the drain/cursor logic and the Ctrl+Enter run gesture
 * without an engine.
 */

#include <gtest/gtest.h>

#include <QtTest/QTest>
#include <QtTest/QSignalSpy>

#include <QScrollBar>
#include <QString>
#include <QTextBlock>
#include <QTextCursor>
#include <QTextDocument>
#include <QToolButton>

#include "script/ScriptConsole.hpp"
#include "ui/UIContext.hpp"
#include "ui/items/CodeEditor.hpp"
#include "ui/panels/ScriptConsolePanel.hpp"
#include "ui/utils/I18n.hpp"

using namespace neurus;

TEST(ScriptConsolePanelTest, RefreshDrainsConsoleBufferIdempotently)
{
	ScriptConsolePanel panel;
	ScriptConsoleBuffer buffer;
	auto* output = panel.findChild<CodeEditor*>(QStringLiteral("scriptConsoleOutput"));
	ASSERT_NE(output, nullptr);
	QSignalSpy changes(output->document(), &QTextDocument::contentsChanged);

	UIContext ctx;
	EXPECT_NO_THROW(panel.Refresh(ctx));
	ctx.scriptConsole = &buffer;
	panel.Refresh(ctx);
	changes.clear();
	panel.Refresh(ctx);
	panel.Refresh(ctx);
	EXPECT_EQ(changes.count(), 0);
	EXPECT_TRUE(output->toPlainText().isEmpty());

	buffer.Append(ScriptLineKind::Output, "hello\n");
	buffer.Append(ScriptLineKind::Error, "boom\n");
	panel.Refresh(ctx);
	EXPECT_EQ(output->toPlainText(), QStringLiteral("hello\nboom"));
	QTextCursor cursor = output->textCursor();
	cursor.setPosition(0);
	cursor.setPosition(5, QTextCursor::KeepAnchor);
	output->setTextCursor(cursor);
	const int scrollPosition = output->verticalScrollBar()->value();
	changes.clear();
	panel.Refresh(ctx);
	EXPECT_EQ(changes.count(), 0);
	EXPECT_EQ(output->textCursor().selectedText(), QStringLiteral("hello"));
	EXPECT_EQ(output->verticalScrollBar()->value(), scrollPosition);

	buffer.Clear();
	panel.Refresh(ctx);
	EXPECT_TRUE(output->toPlainText().isEmpty());
	EXPECT_GT(changes.count(), 0);
	changes.clear();
	panel.Refresh(ctx);
	panel.Refresh(ctx);
	EXPECT_EQ(changes.count(), 0);
	buffer.Append(ScriptLineKind::Output, "after reset");
	panel.Refresh(ctx);
	EXPECT_EQ(output->toPlainText(), QStringLiteral("after reset"));
}

TEST(ScriptConsolePanelTest, RingWrapAndClearPreserveNewOutput)
{
	ScriptConsolePanel panel;
	ScriptConsoleBuffer buffer;
	UIContext ctx;
	ctx.scriptConsole = &buffer;
	auto* output = panel.findChild<CodeEditor*>(QStringLiteral("scriptConsoleOutput"));
	ASSERT_NE(output, nullptr);
	for (std::size_t i = 0; i < kScriptConsoleCapacity; ++i)
		buffer.Append(ScriptLineKind::Output, "line " + std::to_string(i));
	panel.Refresh(ctx);
	buffer.Append(ScriptLineKind::Output, "wrapped");
	panel.Refresh(ctx);
	EXPECT_EQ(output->document()->blockCount(), static_cast<int>(kScriptConsoleCapacity));
	EXPECT_EQ(output->document()->firstBlock().text(), QStringLiteral("line 1"));
	EXPECT_EQ(output->document()->lastBlock().text(), QStringLiteral("wrapped"));

	QToolButton* clear = nullptr;
	for (auto* button : panel.findChildren<QToolButton*>())
		if (button->text() == I18n::instance().translate("Clear"))
			clear = button;
	ASSERT_NE(clear, nullptr);
	clear->click();
	panel.Refresh(ctx);
	EXPECT_TRUE(output->toPlainText().isEmpty());
	EXPECT_EQ(buffer.Size(), kScriptConsoleCapacity);
	buffer.Append(ScriptLineKind::Output, "fresh");
	panel.Refresh(ctx);
	EXPECT_EQ(output->toPlainText(), QStringLiteral("fresh"));

	buffer.Clear();
	panel.Refresh(ctx);
	buffer.Append(ScriptLineKind::Output, "after reset");
	panel.Refresh(ctx);
	EXPECT_EQ(output->toPlainText(), QStringLiteral("after reset"));
}

TEST(ScriptConsolePanelTest, CtrlEnterEmitsRunSnippetWithInput)
{
	ScriptConsolePanel panel;
	auto* input = panel.findChild<CodeEditor*>(QStringLiteral("scriptConsoleInput"));
	ASSERT_NE(input, nullptr);
	input->setCode("x = 1");

	QString received;
	QObject::connect(&panel, &ScriptConsolePanel::runSnippetRequested,
	                 [&received](const QString& code) { received = code; });

	QTest::keyClick(input, Qt::Key_Return, Qt::ControlModifier);
	EXPECT_EQ(received, QStringLiteral("x = 1"));
}
